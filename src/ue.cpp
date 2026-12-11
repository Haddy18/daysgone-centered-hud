#include "ue.hpp"
#include "log.hpp"
#include "region_cache.hpp"

#include <windows.h>

#include <iterator>
#include <unordered_map>
#include <unordered_set>

namespace ue {

Globals g;

namespace {

constexpr int kNamesPerChunk = 16384;
constexpr int kNameChunks = 128;
constexpr int kNameEntryString = 0x12; // Bend adds a 16-bit field before the string (stock 4.10: 0x10)
constexpr int kMaxChainDepth = 64;     // outer/super chains; a corrupt pointer can otherwise loop forever

bool Readable(const void* p, size_t len) {
    thread_local coop::ReadableRegionCache cache;
    return cache.Readable(reinterpret_cast<uintptr_t>(p), len, GetTickCount64(),
                          [](uintptr_t address, coop::ReadableRegionCache::Region& region) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(address), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
            return false;
        if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
        if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            return false;
        region.base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        region.limit = region.base + mbi.RegionSize;
        return true;
    });
}

const uint8_t* EntryAt(const uint8_t* names, int32_t index) {
    if (!names || index < 0) return nullptr;
    auto chunks = reinterpret_cast<uint8_t* const* const*>(names);
    int c = index / kNamesPerChunk;
    if (c >= kNameChunks || !chunks[c]) return nullptr;
    return reinterpret_cast<const uint8_t*>(chunks[c][index % kNamesPerChunk]);
}

bool EntryIs(const uint8_t* names, int32_t index, const char* text) {
    auto chunks = reinterpret_cast<uint8_t* const* const*>(names);
    if (!Readable(chunks, sizeof(void*))) return false;
    auto chunk = chunks[index / kNamesPerChunk];
    if (!Readable(chunk, sizeof(void*) * (index % kNamesPerChunk + 1))) return false;
    auto entry = reinterpret_cast<const uint8_t*>(chunk[index % kNamesPerChunk]);
    size_t n = std::strlen(text) + 1;
    if (!Readable(entry, kNameEntryString + n)) return false;
    return (*reinterpret_cast<const int32_t*>(entry) & 1) == 0 &&
           std::memcmp(entry + kNameEntryString, text, n) == 0;
}

int32_t NameCount() { return *reinterpret_cast<const int32_t*>(g.names + kNameChunks * 8); }

struct CachedName {
    int32_t index = -1;
    ULONGLONG retryAt = 0;
};

std::unordered_map<std::string, CachedName>& NameCache() {
    static std::unordered_map<std::string, CachedName> cache;
    return cache;
}

struct CachedLookup {
    UObject* object = nullptr;
    UObject* type = nullptr;
    UObject* outer = nullptr;
    FName name{}, outerName{};
    int32_t index = -1, serial = 0;
    ULONGLONG retryAt = 0;

    UObject* Get() const {
        if (!object || index < 0 || index >= ObjectCount()) return nullptr;
        auto items = *reinterpret_cast<uint8_t**>(g.objectArray + 0x10);
        auto item = items + static_cast<size_t>(index) * 0x10;
        if (*reinterpret_cast<UObject**>(item) != object || *reinterpret_cast<int32_t*>(item + 0xc) != serial ||
            (*reinterpret_cast<int32_t*>(item + 8) & (ItemFlagPendingKill | ItemFlagUnreachable))) return nullptr;
        if (object->cls != type || object->outer != outer || object->name.index != name.index ||
            object->name.number != name.number ||
            (outer && (outer->name.index != outerName.index || outer->name.number != outerName.number))) return nullptr;
        return object;
    }

    void Set(UObject* value) {
        object = value;
        index = value ? value->internalIndex : -1;
        if (value) {
            type = value->cls;
            outer = value->outer;
            name = value->name;
            outerName = outer ? outer->name : FName{};
            auto items = *reinterpret_cast<uint8_t**>(g.objectArray + 0x10);
            serial = *reinterpret_cast<int32_t*>(items + static_cast<size_t>(index) * 0x10 + 0xc);
        } else retryAt = GetTickCount64() + 1000;
    }
};

} // namespace

bool InitNames(std::string& diag) {
    auto base = reinterpret_cast<uint8_t*>(g.imageBase);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (std::memcmp(sec->Name, ".data", 6) != 0) continue;
        auto start = base + sec->VirtualAddress;
        auto end = start + sec->Misc.VirtualSize;
        for (auto p = start; p + 8 <= end; p += 8) {
            uint8_t* candidates[2] = {p, *reinterpret_cast<uint8_t**>(p)};
            for (uint8_t* c : candidates) {
                if (!Readable(c, kNameChunks * 8 + 8)) continue;
                if (!EntryIs(c, 0, "None") || !EntryIs(c, 1, "ByteProperty")) continue;
                int32_t count = *reinterpret_cast<int32_t*>(c + kNameChunks * 8);
                if (count < 1000 || count > kNamesPerChunk * kNameChunks) continue;
                g.names = c;
                char msg[160];
                std::snprintf(msg, sizeof msg, "GNames %s at rva 0x%llx, %d names",
                              c == p ? "inline" : "via pointer",
                              static_cast<unsigned long long>(p - base), count);
                diag = msg;
                return true;
            }
        }
    }
    diag = "GNames not found in .data";
    return false;
}

std::string NameString(int32_t index) {
    auto e = EntryAt(g.names, index);
    if (!e || !Readable(e, kNameEntryString + 1)) return "<bad-name>";
    if (*reinterpret_cast<const int32_t*>(e) & 1) {
        std::string out;
        for (auto w = reinterpret_cast<const wchar_t*>(e + kNameEntryString); *w; ++w)
            out.push_back(*w < 128 ? static_cast<char>(*w) : '?');
        return out;
    }
    return reinterpret_cast<const char*>(e + kNameEntryString);
}

// A miss scans every GNames entry, and FindChild looks names up on each property or function access, so
// misses are remembered too. Names appear as assets stream in, hence the retry.
int32_t FindNameIndex(const char* s) {
    constexpr ULONGLONG kMissRetryMs = 3000;
    if (!s || !*s) return -1;
    auto& cache = NameCache();
    ULONGLONG now = GetTickCount64();
    auto it = cache.find(s);
    if (it != cache.end() && (it->second.index >= 0 || now < it->second.retryAt)) return it->second.index;
    int32_t n = NameCount();
    for (int32_t i = 0; i < n; ++i) {
        auto e = EntryAt(g.names, i);
        if (e && !(*reinterpret_cast<const int32_t*>(e) & 1) &&
            std::strcmp(reinterpret_cast<const char*>(e + kNameEntryString), s) == 0) {
            cache[s] = {i, 0};
            return i;
        }
    }
    cache[s] = {-1, now + kMissRetryMs};
    return -1;
}

int32_t ObjectCount() { return *reinterpret_cast<int32_t*>(g.objectArray + 0x1c); }

UObject* ObjectAt(int32_t i) {
    if (i < 0 || i >= ObjectCount()) return nullptr;
    auto items = *reinterpret_cast<uint8_t**>(g.objectArray + 0x10);
    return *reinterpret_cast<UObject**>(items + static_cast<size_t>(i) * 0x10);
}

bool IsLive(const UObject* obj) {
    if (!Readable(obj, sizeof(UObject)) || obj->internalIndex < 0 || obj->internalIndex >= ObjectCount()) return false;
    auto items = *reinterpret_cast<uint8_t**>(g.objectArray + 0x10);
    auto item = items + static_cast<size_t>(obj->internalIndex) * 0x10;
    if (*reinterpret_cast<UObject**>(item) != obj) return false;
    return (*reinterpret_cast<int32_t*>(item + 8) & (ItemFlagPendingKill | ItemFlagUnreachable)) == 0;
}

std::shared_ptr<UObject> RetainObject(UObject* obj) {
    constexpr LONG rootSet = 1L << 30;
    static std::unordered_map<UObject*, std::weak_ptr<UObject>> retained;
    if (!IsLive(obj)) {
        coop::Log("reflection: cannot retain a non-live object");
        return {};
    }
    if (auto existing = retained[obj].lock()) return existing;
    for (auto it = retained.begin(); it != retained.end();)
        it = it->second.expired() ? retained.erase(it) : std::next(it);
    auto items = *reinterpret_cast<uint8_t**>(g.objectArray + 0x10);
    int32_t index = obj->internalIndex;
    auto flags = reinterpret_cast<volatile LONG*>(items + static_cast<size_t>(index) * 0x10 + 8);
    bool alreadyRooted = (InterlockedOr(flags, rootSet) & rootSet) != 0;
    auto result = std::shared_ptr<UObject>(obj, [index, alreadyRooted](UObject* value) {
        if (!alreadyRooted && ObjectAt(index) == value) {
            auto current = *reinterpret_cast<uint8_t**>(g.objectArray + 0x10);
            InterlockedAnd(reinterpret_cast<volatile LONG*>(current + static_cast<size_t>(index) * 0x10 + 8),
                           ~(1L << 30));
        }
    });
    retained[obj] = result;
    return result;
}

UObject* ResolveWeak(uint64_t weak) {
    auto index = static_cast<int32_t>(weak & 0xffffffff);
    auto serial = static_cast<int32_t>(weak >> 32);
    if (serial == 0 || index < 0 || index >= ObjectCount()) return nullptr;
    auto items = *reinterpret_cast<uint8_t**>(g.objectArray + 0x10);
    if (*reinterpret_cast<int32_t*>(items + static_cast<size_t>(index) * 0x10 + 0xc) != serial) return nullptr;
    auto obj = ObjectAt(index);
    return IsLive(obj) ? obj : nullptr;
}

std::string Name(const UObject* obj) {
    if (!obj) return "None";
    std::string s = NameString(obj->name.index);
    if (obj->name.number > 0) s += "_" + std::to_string(obj->name.number - 1);
    return s;
}

std::string FullName(const UObject* obj) {
    if (!obj) return "None";
    std::string path = Name(obj);
    int depth = 0;
    for (auto o = obj->outer; o && ++depth < kMaxChainDepth; o = o->outer) path = Name(o) + "." + path;
    return (obj->cls ? Name(obj->cls) : "<no-class>") + " " + path;
}

UObject* Super(const UObject* s) {
    return *reinterpret_cast<UObject* const*>(reinterpret_cast<const uint8_t*>(s) + off::StructSuper);
}

bool IsA(const UObject* obj, const UObject* cls) {
    if (!obj || !cls) return false;
    int depth = 0;
    for (auto c = obj->cls; c && ++depth < kMaxChainDepth; c = Super(c))
        if (c == cls) return true;
    return false;
}

bool IsDefaultOrArchetype(const UObject* obj) {
    return obj->flags & (RF_ClassDefaultObject | RF_ArchetypeObject);
}

int32_t SplitNameNumber(const std::string& text, int32_t& number) {
    number = 0;
    if (text.empty() || text.back() < '0' || text.back() > '9') return FindNameIndex(text.c_str()); // hot path
    auto split = SplitFNameNumber(text);
    if (split.number) {
        int32_t base = FindNameIndex(split.base.c_str());
        if (base >= 0) {
            number = split.number;
            return base;
        }
    }
    return FindNameIndex(text.c_str());
}

// Accepts a short object name or "Outer.Name" (e.g. "/Game/Animation/Deacon/run/run.Run").
UObject* FindObject(const char* name, const UObject* cls) {
    if (!name || !*name) return nullptr;
    static std::unordered_map<std::string, std::unordered_map<const UObject*, CachedLookup>> cache;
    auto& entry = cache[name][cls];
    if (auto object = entry.Get()) return object;
    if (!entry.object && GetTickCount64() < entry.retryAt) return nullptr;
    std::string full(name), outer;
    auto dot = full.rfind('.');
    if (dot != std::string::npos) {
        outer = full.substr(0, dot);
        full = full.substr(dot + 1);
    }
    // FName keeps a trailing "_<digits>" as its number: "swm_atk_right_165" is "swm_atk_right" number 166.
    int32_t number = 0;
    int32_t idx = SplitNameNumber(full, number);
    if (idx < 0) { entry.Set(nullptr); return nullptr; }
    for (int32_t i = 0, n = ObjectCount(); i < n; ++i) {
        auto o = ObjectAt(i);
        if (!o || o->name.index != idx || o->name.number != number || (cls && !IsA(o, cls))) continue;
        if (!outer.empty() && (!o->outer || Name(o->outer) != outer)) continue;
        if (!IsLive(o)) continue;
        entry.Set(o);
        return o;
    }
    entry.Set(nullptr);
    return nullptr;
}

bool IsFullyLoaded(const UObject* obj) {
    return IsLive(obj) && (obj->flags & (RF_NeedLoad | RF_NeedPostLoad)) == 0;
}

UObject* FindLoadedObject(const char* name, const UObject* cls) {
    auto object = FindObject(name, cls);
    return IsFullyLoaded(object) ? object : nullptr;
}

UObject* FindClass(const char* name) {
    static std::unordered_map<std::string, CachedLookup> cache;
    auto& entry = cache[name];
    if (auto object = entry.Get()) return object;
    if (!entry.object && GetTickCount64() < entry.retryAt) return nullptr;
    int32_t number = 0;
    int32_t idx = SplitNameNumber(name, number);
    if (idx < 0) { entry.Set(nullptr); return nullptr; }
    for (int32_t i = 0, n = ObjectCount(); i < n; ++i) {
        auto o = ObjectAt(i);
        if (!o || o->name.index != idx || o->name.number != number || !o->cls) continue;
        std::string meta = Name(o->cls);
        if (meta.size() >= 5 && meta.compare(meta.size() - 5, 5, "Class") == 0 && IsLive(o)) {
            entry.Set(o);
            return o;
        }
    }
    entry.Set(nullptr);
    return nullptr;
}

UObject* FindDefaultObject(const char* className) {
    std::string n = std::string("Default__") + className;
    return FindObject(n.c_str());
}

UObject* FindChild(const UObject* s, const char* name) {
    // The FName number counts too: "Finished_0" is "Finished" number 1, and "Finished" must not match it.
    int32_t number = 0;
    int32_t idx = SplitNameNumber(name ? name : "", number);
    if (idx < 0) return nullptr;
    for (; s; s = Super(s)) {
        auto f = *reinterpret_cast<UObject* const*>(reinterpret_cast<const uint8_t*>(s) + off::StructChildren);
        for (; f; f = *reinterpret_cast<UObject* const*>(reinterpret_cast<const uint8_t*>(f) + off::FieldNext))
            if (f->name.index == idx && f->name.number == number) return f;
    }
    return nullptr;
}

UObject* FindFunction(const UObject* cls, const char* name) {
    auto f = FindChild(cls, name);
    return f && Name(f->cls) == "Function" ? f : nullptr;
}

int PropertyOffset(const UObject* prop) {
    return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(prop) + g.propertyOffsetField);
}

bool GetBoolProp(UObject* obj, const char* name, bool& out, uint8_t* maskOut) {
    if (!IsLive(obj)) return false;
    auto property = FindChild(obj->cls, name);
    if (!property) return false;
    // UBoolProperty: FieldSize, ByteOffset, ByteMask, FieldMask directly after the 0x78-byte UProperty
    // (Offset_Internal sits at 0x50 in this build; measured live on bPooledSpawnInUse).
    auto fields = reinterpret_cast<const uint8_t*>(property) + 0x78;
    if (!ReadableMemory(fields, 4)) return false;
    uint8_t fieldSize = fields[0], byteOffset = fields[1], byteMask = fields[2];
    if (!fieldSize || fieldSize > 8 || byteOffset >= fieldSize || !byteMask || (byteMask & (byteMask - 1))) return false;
    auto value = *(reinterpret_cast<const uint8_t*>(obj) + PropertyOffset(property) + byteOffset);
    out = (value & byteMask) != 0;
    if (maskOut) *maskOut = byteMask;
    return true;
}

bool SetBoolProp(UObject* obj, const char* name, bool value) {
    if (!IsLive(obj)) return false;
    auto property = FindChild(obj->cls, name);
    if (!property) return false;
    auto fields = reinterpret_cast<const uint8_t*>(property) + 0x78;
    if (!ReadableMemory(fields, 4)) return false;
    uint8_t fieldSize = fields[0], byteOffset = fields[1], byteMask = fields[2];
    if (!fieldSize || fieldSize > 8 || byteOffset >= fieldSize || !byteMask || (byteMask & (byteMask - 1))) return false;
    auto at = reinterpret_cast<uint8_t*>(obj) + PropertyOffset(property) + byteOffset;
    *at = value ? (*at | byteMask) : (*at & ~byteMask);
    return true;
}

bool DetectPropertyOffsetField(std::string& diag) {
    auto statics = FindClass("GameplayStatics");
    auto fn = statics ? FindFunction(statics, "GetPlayerPawn") : nullptr;
    if (!fn) {
        diag = "GameplayStatics.GetPlayerPawn not found";
        return false;
    }
    auto world = FindChild(fn, "WorldContextObject");
    auto index = FindChild(fn, "PlayerIndex");
    auto ret = FindChild(fn, "ReturnValue");
    if (!world || !index || !ret) {
        diag = "GetPlayerPawn parameters not found";
        return false;
    }
    for (int field = 0x40; field <= 0x74; field += 4) {
        auto at = [field](UObject* p) {
            return *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(p) + field);
        };
        if (at(world) == 0 && at(index) == 8 && at(ret) == 0x10) {
            g.propertyOffsetField = field;
            diag = "UProperty::Offset_Internal at +0x" + [](int v) {
                char b[16];
                std::snprintf(b, sizeof b, "%x", v);
                return std::string(b);
            }(field);
            return true;
        }
    }
    diag = "UProperty::Offset_Internal not identified";
    return false;
}

Call::Call(UObject* target, const char* function) : target_(target), fn_(nullptr) {
    if (!IsLive(target)) return;
    fn_ = FindFunction(target->cls, function);
    if (!fn_) {
        reportError(function);
        return;
    }
    auto size = *reinterpret_cast<uint16_t*>(reinterpret_cast<uint8_t*>(fn_) + off::FunctionParmsSize);
    buf_.assign(size, 0);
}

int Call::offsetOf(const char* param) const {
    if (!fn_) return -1;
    auto p = FindChild(fn_, param);
    return p ? PropertyOffset(p) : -1;
}

void Call::reportError(const char* detail) const {
    static std::unordered_set<std::string> reported;
    std::string key = Name(IsLive(target_) ? target_->cls : nullptr) + "." + Name(fn_) + ":" + detail;
    if (reported.insert(key).second)
        coop::Log("reflection: missing function or invalid parameter %s; call rejected", key.c_str());
}

int Call::checkedOffset(const char* param, size_t size) const {
    int offset = offsetOf(param);
    if (offset < 0 || static_cast<size_t>(offset) > buf_.size() ||
        size > buf_.size() - static_cast<size_t>(offset)) {
        reportError(param);
        return -1;
    }
    return offset;
}

bool Call::invoke() {
    if (!ok() || !IsLive(target_)) return false;
    g.processEvent(target_, fn_, buf_.data());
    return true;
}

bool ReadableMemory(const void* p, size_t len) {
    return Readable(p, len);
}

bool BoundFunction::Bind(UObject* cls, const char* function, std::initializer_list<const char*> params) {
    fn_ = nullptr;
    cls_ = cls;
    auto fn = cls ? FindFunction(cls, function) : nullptr;
    if (!fn) return false;
    size_t total = *reinterpret_cast<uint16_t*>(reinterpret_cast<uint8_t*>(fn) + off::FunctionParmsSize);
    offsets_.clear();
    for (auto name : params) {
        auto property = FindChild(fn, name);
        if (!property) {
            coop::Log("reflection: %s.%s has no parameter %s", Name(cls).c_str(), function, name);
            return false;
        }
        int offset = PropertyOffset(property);
        int size = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(property) + off::PropertyElementSize);
        if (offset < 0 || size <= 0 || static_cast<size_t>(offset + size) > total) return false;
        offsets_.push_back(offset);
    }
    buf_.assign(total, 0);
    fn_ = fn;
    return true;
}

bool BoundFunction::Invoke(UObject* target) {
    if (!fn_ || !IsLive(target) || !IsA(target, cls_)) return false;
    g.processEvent(target, fn_, buf_.data());
    return true;
}

bool ReadStructFields(const void* data, size_t size, std::initializer_list<StructField> fields, void* out, size_t outSize) {
    auto bytes = static_cast<const uint8_t*>(data);
    for (auto field : fields) {
        auto structure = FindObject(field.structure, FindClass("ScriptStruct"));
        auto property = structure ? FindChild(structure, field.member) : nullptr;
        if (!property) {
            coop::Log("reflection: missing struct member %s.%s", field.structure, field.member);
            return false;
        }
        int offset = PropertyOffset(property);
        int length = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(property) + off::PropertyElementSize);
        if (offset < 0 || length <= 0 || static_cast<size_t>(offset) > size ||
            static_cast<size_t>(length) > size - static_cast<size_t>(offset)) {
            coop::Log("reflection: invalid struct member bounds %s.%s", field.structure, field.member);
            return false;
        }
        bytes += offset;
        size = static_cast<size_t>(length);
    }
    if (outSize > size) return false;
    std::memcpy(out, bytes, outSize);
    return true;
}

} // namespace ue
