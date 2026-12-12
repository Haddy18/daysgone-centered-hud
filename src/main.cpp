// Days Gone centered HUD - pulls the edge-anchored UMG HUD toward a centered box
// on ultrawide displays, by rewriting the horizontal anchors of the HUD widgets.
//
// Runs inside DaysGone.exe as a version.dll proxy (the game imports three
// version.dll functions). The engine bridge in ue.cpp/ue.hpp comes from the
// MIT-licensed "Theys Gone" project (see LICENSE.theys-gone) and is laid out for
// Steam build 19221447, which this mod verifies before touching anything.
#include "ue.hpp"
#include "log.hpp"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace ue;
using coop::Log;
using coop::LogIfFree;
using coop::LogOpen;

namespace {

// ---- Game build --------------------------------------------------------------------------------
constexpr uint8_t kPrologue[19] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
                                   0x41, 0x57, 0x48, 0x81, 0xEC, 0xF0, 0x00, 0x00, 0x00};
constexpr uintptr_t kProcessEventRva = 0x1AC2A20;
constexpr uintptr_t kObjectArrayRva = 0x4C12290;
constexpr DWORD kExpectedTimestamp = 0x68754d46;
constexpr DWORD kExpectedImageSize = 0x093f0000;

// ---- State -------------------------------------------------------------------------------------
HMODULE g_self = nullptr;
std::wstring g_basePath; // ...\BendGame\Binaries\Win64\DaysGoneHud
volatile LONG g_started = 0;
std::atomic<DWORD> g_gameThread{0};
std::atomic<bool> g_inTick{false};
bool g_ready = false;
bool g_failed = false;
double g_nextTick = 0;
UObject* g_hud = nullptr;
UObject* g_widgetClass = nullptr;

struct Settings {
    bool enabled = true;
    bool discover = true;
    bool menus = true;
    double aspect = 16.0 / 9.0;
    double widthFraction = 0.0; // 0: derive the HUD box width from Aspect
} g_cfg;

// FAnchorData: FMargin (L, T, R, B), FAnchors (Min.X, Min.Y, Max.X, Max.Y), FVector2D alignment.
struct CanvasLayout {
    float left, top, right, bottom;
    float minX, minY, maxX, maxY;
    float alignX, alignY;
};
static_assert(sizeof(CanvasLayout) == 40, "FAnchorData is 10 floats");

// What we last wrote, to detect the game resetting a slot and to avoid fighting animations.
std::unordered_map<UObject*, CanvasLayout> g_applied;
std::unordered_map<UObject*, CanvasLayout> g_original;
// Menu trees already dumped, so Discover logs each screen once.
std::unordered_map<UObject*, bool> g_dumpedTrees;
// HUD box margin of the current tick, for the pages that are slid instead of
// anchored (see TranslateWidget).
double g_margin = 0.25;

double Now() { return static_cast<double>(GetTickCount64()) / 1000.0; }

// Walks the live objects straight out of GUObjectArray. ObjectAt()+IsLive()
// validates every pointer with a memory probe, which is far too slow at the
// four passes a second the menu layer needs (it alone hitched the game).
template <typename Fn> void ForEachLiveObject(Fn&& fn) {
    const int32_t count = ObjectCount();
    if (count <= 0) return;
    auto items = *reinterpret_cast<uint8_t**>(g.objectArray + 0x10);
    for (int32_t i = 0; i < count; ++i) {
        auto item = items + static_cast<size_t>(i) * 0x10;
        auto obj = *reinterpret_cast<UObject**>(item);
        if (!obj) continue;
        int32_t flags = *reinterpret_cast<int32_t*>(item + 8);
        if (flags & (ItemFlagPendingKill | ItemFlagUnreachable)) continue;
        fn(obj);
    }
}

void LogOnce(const std::string& text) {
    static std::unordered_map<std::string, bool> seen;
    if (seen.emplace(text, true).second) Log("%s", text.c_str());
}

// ---- Reflection helpers ------------------------------------------------------------------------
UObject* PropObject(UObject* obj, const char* name) {
    if (!IsLive(obj)) return nullptr;
    auto property = FindChild(obj->cls, name);
    if (!property) return nullptr;
    int offset = PropertyOffset(property);
    if (offset <= 0) return nullptr;
    UObject* value = nullptr;
    std::memcpy(&value, reinterpret_cast<uint8_t*>(obj) + offset, sizeof value);
    return IsLive(value) ? value : nullptr;
}

bool ReadStructProperty(UObject* obj, const char* name, void* out, size_t size) {
    if (!IsLive(obj)) return false;
    auto property = FindChild(obj->cls, name);
    if (!property) return false;
    int offset = PropertyOffset(property);
    int element = *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(property) + off::PropertyElementSize);
    if (offset < 0 || element < static_cast<int>(size)) return false;
    std::memcpy(out, reinterpret_cast<uint8_t*>(obj) + offset, size);
    return true;
}

bool ReadLayout(UObject* slot, CanvasLayout& layout) {
    return ReadStructProperty(slot, "LayoutData", &layout, sizeof layout);
}

// "16:9", "21:9", "2.3333" — all accepted for HudAspect.
bool ParseAspect(const wchar_t* text, double& aspect) {
    const wchar_t* colon = wcschr(text, L':');
    double value = 0;
    if (colon) {
        double width = _wtof(text), height = _wtof(colon + 1);
        if (width > 0 && height > 0) value = width / height;
    } else {
        value = _wtof(text);
    }
    if (value <= 0.5 || value >= 5.0) return false;
    aspect = value;
    return true;
}

// Only the shape keys can change while the game runs; Enabled/Discover/Menus
// are read at load.
void LoadTuning() {
    std::wstring ini = g_basePath + L".ini";
    wchar_t text[64] = L"";
    GetPrivateProfileStringW(L"DaysGoneHud", L"HudAspect", L"1.7777778", text, 64, ini.c_str());
    double aspect = g_cfg.aspect;
    if (ParseAspect(text, aspect) && std::fabs(aspect - g_cfg.aspect) > 0.0005) {
        g_cfg.aspect = aspect;
        Log("config: HudAspect=%ls -> %.5f", text, aspect);
    }
    GetPrivateProfileStringW(L"DaysGoneHud", L"HudWidthFraction", L"0", text, 64, ini.c_str());
    double fraction = _wtof(text);
    if (fraction < 0) fraction = 0;
    if ((fraction <= 0.1 || fraction > 1.0) && fraction != 0) fraction = g_cfg.widthFraction;
    if (fraction != g_cfg.widthFraction) {
        g_cfg.widthFraction = fraction <= 0.1 ? 0.0 : fraction;
        Log("config: HudWidthFraction=%.3f", g_cfg.widthFraction);
    }
}

// ---- Settings ----------------------------------------------------------------------------------
void LoadConfig() {
    std::wstring ini = g_basePath + L".ini";
    g_cfg.enabled = GetPrivateProfileIntW(L"DaysGoneHud", L"Enabled", 1, ini.c_str()) != 0;
    g_cfg.discover = GetPrivateProfileIntW(L"DaysGoneHud", L"Discover", 0, ini.c_str()) != 0;
    g_cfg.menus = GetPrivateProfileIntW(L"DaysGoneHud", L"Menus", 1, ini.c_str()) != 0;
    wchar_t text[64] = L"";
    GetPrivateProfileStringW(L"DaysGoneHud", L"HudAspect", L"1.7777778", text, 64, ini.c_str());
    double aspect = g_cfg.aspect;
    if (ParseAspect(text, aspect)) g_cfg.aspect = aspect;
    GetPrivateProfileStringW(L"DaysGoneHud", L"HudWidthFraction", L"0", text, 64, ini.c_str());
    double fraction = _wtof(text);
    if (fraction > 0.1 && fraction <= 1.0) g_cfg.widthFraction = fraction;
    Log("config: enabled=%d discover=%d menus=%d aspect=%.5f widthFraction=%.3f", g_cfg.enabled ? 1 : 0,
        g_cfg.discover ? 1 : 0, g_cfg.menus ? 1 : 0, g_cfg.aspect, g_cfg.widthFraction);
}

struct FindWindowState {
    HWND best = nullptr;
    LONG area = 0;
};

BOOL CALLBACK FindLargestWindow(HWND hwnd, LPARAM param) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd)) return TRUE;
    RECT rect{};
    if (!GetClientRect(hwnd, &rect)) return TRUE;
    LONG area = (rect.right - rect.left) * (rect.bottom - rect.top);
    auto state = reinterpret_cast<FindWindowState*>(param);
    if (area > state->area) {
        state->area = area;
        state->best = hwnd;
    }
    return TRUE;
}

// The game window can be windowed and its resolution is what the HUD canvases
// actually use; the desktop mode is not reliable while a display mode change
// is pending.
bool GameWindowSize(int& width, int& height) {
    FindWindowState state;
    EnumWindows(FindLargestWindow, reinterpret_cast<LPARAM>(&state));
    if (!state.best) return false;
    RECT rect{};
    if (!GetClientRect(state.best, &rect)) return false;
    width = rect.right - rect.left;
    height = rect.bottom - rect.top;
    return width > 0 && height > 0;
}

// The HUD box as a fraction of the screen width. A 16:9 box on 5120x1440 is 0.5.
double HudWidthFraction() {
    if (g_cfg.widthFraction > 0) return g_cfg.widthFraction;
    int width = 0, height = 0;
    if (!GameWindowSize(width, height)) {
        width = GetSystemMetrics(SM_CXSCREEN);
        height = GetSystemMetrics(SM_CYSCREEN);
    }
    if (width <= 0 || height <= 0) return 1.0;
    const double fraction = (height * g_cfg.aspect) / width;
    LogOnce("hud: window " + std::to_string(width) + "x" + std::to_string(height) + " fraction " +
            std::to_string(fraction));
    return fraction > 0.2 && fraction < 1.0 ? fraction : 1.0;
}

// ---- HUD widgets -------------------------------------------------------------------------------
UObject* HudClass(double now) {
    static double next = 0;
    if (IsLive(g_widgetClass)) return g_widgetClass;
    if (now < next) return nullptr;
    next = now + 3;
    g_widgetClass = FindClass("UI_HudWidget_C");
    return g_widgetClass;
}

UObject* FindHud(double now) {
    if (IsLive(g_hud) && !IsDefaultOrArchetype(g_hud)) return g_hud;
    static double next = 0;
    auto cls = HudClass(now);
    if (!cls || now < next) return nullptr;
    next = now + 3;
    UObject* found = nullptr;
    ForEachLiveObject([&](UObject* obj) {
        if (!found && obj->cls == cls && !IsDefaultOrArchetype(obj)) found = obj;
    });
    if (found) g_hud = found;
    return found;
}

// Full-screen effect canvases must keep their anchors; compressing them would
// shrink the vignette / reticles instead of moving HUD elements.
bool ShouldMove(const std::string& name, bool fixed) {
    static const char* kSkip[] = {"EdgeMarkers", "AspectBars"};
    static const char* kCompress[] = {"_Objectives", "TopLeftNotificationArea", "Weapon"};
    for (auto skip : kSkip)
        if (name == skip) return false;
    if (fixed) return true;
    for (auto compress : kCompress)
        if (name == compress) return true;
    return false;
}

bool PanelChildren(UObject* panel, std::vector<UObject*>& out) {
    Call count(panel, "GetChildrenCount");
    if (!count.ok() || !count.has("ReturnValue") || !count.invoke()) return false;
    int n = count.get<int>("ReturnValue");
    if (n < 0 || n > 4096) return false;
    out.clear();
    for (int i = 0; i < n; ++i) {
        Call child(panel, "GetChildAt");
        if (!child.ok()) return false;
        child.set("Index", i);
        if (!child.invoke()) return false;
        auto widget = child.get<UObject*>("ReturnValue");
        if (IsLive(widget)) out.push_back(widget);
    }
    return true;
}

const char* SlotClassName(UObject* widget) {
    auto slot = PropObject(widget, "Slot");
    return slot ? Name(slot->cls).c_str() : "none";
}

// Rewrites only the horizontal anchors: 0 -> margin, 0.5 -> 0.5, 1 -> 1 - margin.
// Anchors are normalized, so this needs no DPI or pixel conversion, and the
// widget's offsets keep their relation to the edge it is pinned to.
bool ShiftWidget(UObject* widget, double margin) {
    auto slot = PropObject(widget, "Slot");
    if (!slot) return false;
    std::string slotClass = Name(slot->cls);
    if (slotClass != "CanvasPanelSlot") return false;
    CanvasLayout current;
    if (!ReadLayout(slot, current)) return false;

    // Always map from the anchors the game set, never from ours: the transform
    // is not idempotent and compounding it would collapse the HUD to the centre.
    auto stored = g_original.find(widget);
    if (stored == g_original.end()) stored = g_original.emplace(widget, current).first;
    const CanvasLayout& base = stored->second;

    const float m = static_cast<float>(margin);
    auto map = [m](float a) { return m + a * (1.0f - 2.0f * m); };
    CanvasLayout target = current;
    target.minX = map(base.minX);
    target.maxX = map(base.maxX);
    if (std::fabs(current.minX - target.minX) < 0.0005f && std::fabs(current.maxX - target.maxX) < 0.0005f)
        return false;

    Call call(slot, "SetLayout");
    if (!call.ok() || !call.has("InLayoutData")) {
        LogOnce("hud: " + std::string(Name(widget)) + " has no CanvasPanelSlot::SetLayout");
        return false;
    }
    call.set("InLayoutData", target);
    if (!call.invoke()) {
        LogOnce("hud: SetLayout failed on " + std::string(Name(widget)));
        return false;
    }
    bool first = g_applied.find(widget) == g_applied.end();
    g_applied[widget] = target;
    if (first)
        Log("hud: %-28s x %.3f..%.3f -> %.3f..%.3f", Name(widget).c_str(), base.minX, base.maxX,
            target.minX, target.maxX);
    return true;
}

void RestoreWidgets() {
    for (auto& [widget, layout] : g_original) {
        auto slot = IsLive(widget) ? PropObject(widget, "Slot") : nullptr;
        if (!slot) continue;
        Call call(slot, "SetLayout");
        if (call.ok() && call.has("InLayoutData")) {
            call.set("InLayoutData", layout);
            call.invoke();
        }
    }
    Log("hud: restored %zu widget slots", g_original.size());
    g_original.clear();
    g_applied.clear();
}

void DumpTree(UObject* hud) {
    auto tree = PropObject(hud, "WidgetTree");
    auto root = tree ? PropObject(tree, "RootWidget") : nullptr;
    Log("hud: instance=%s class=%s tree=%s root=%s(%s)", FullName(hud).c_str(), Name(hud->cls).c_str(),
        tree ? "yes" : "no", root ? Name(root).c_str() : "?", root ? Name(root->cls).c_str() : "?");
    if (!root) return;

    std::vector<UObject*> children;
    if (PanelChildren(root, children)) {
        Log("hud: root %s has %zu children", Name(root->cls).c_str(), children.size());
        for (size_t i = 0; i < children.size(); ++i) {
            auto child = children[i];
            Log("hud: child[%zu] %-30s %-24s slot=%s", i, Name(child).c_str(), Name(child->cls).c_str(),
                SlotClassName(child));
        }
    } else {
        Log("hud: root %s exposes no child list", Name(root->cls).c_str());
    }

    // Every designer widget of this user widget, with its slot layout, for diagnosis.
    int listed = 0;
    for (int32_t i = 0, n = ObjectCount(); i < n && listed < 200; ++i) {
        auto obj = ObjectAt(i);
        if (!obj || obj->outer != tree || !IsLive(obj) || IsDefaultOrArchetype(obj) || !IsLive(obj->cls))
            continue;
        if (!IsA(obj, FindClass("Widget"))) continue;
        auto slot = PropObject(obj, "Slot");
        CanvasLayout layout{};
        bool hasLayout = slot && ReadLayout(slot, layout);
        Log("hud: widget %-30s %-24s slot=%-18s anchors=%.3f,%.3f..%.3f,%.3f offsets=%.1f,%.1f,%.1f,%.1f",
            Name(obj).c_str(), Name(obj->cls).c_str(), slot ? Name(slot->cls).c_str() : "none",
            hasLayout ? layout.minX : 0.f, hasLayout ? layout.minY : 0.f, hasLayout ? layout.maxX : 0.f,
            hasLayout ? layout.maxY : 0.f, hasLayout ? layout.left : 0.f, hasLayout ? layout.top : 0.f,
            hasLayout ? layout.right : 0.f, hasLayout ? layout.bottom : 0.f);
        ++listed;
    }
    Log("hud: %d designer widgets listed", listed);
}

// Menus (pause, map, journal, ...) are separate user widgets drawn over the
// game. They are discovered by class name and get the same anchor transform as
// the HUD, so edge-anchored panels land on the edges of the centred box while
// stretched backgrounds keep covering the whole screen.
bool IsMenuClass(const std::string& cls) {
    static const char* kTokens[] = {"Pause", "Map",     "Journal", "Inventory", "Craft",  "Skill",
                                    "Shop",  "Store",   "Menu",    "Collect",   "Photo",  "Loading",
                                    "Save",  "Load",    "File",    "Survival",  "Recipe", "Challenge"};
    for (auto token : kTokens)
        if (cls.find(token) != std::string::npos) return true;
    return false;
}

bool IsUserWidget(UObject* obj, UObject* widgetClass) {
    if (!obj || !IsLive(obj) || !IsLive(obj->cls) || IsDefaultOrArchetype(obj)) return false;
    std::string cls = Name(obj->cls);
    if (cls.size() < 3 || cls[cls.size() - 2] != '_' || cls.back() != 'C') return false;
    return !widgetClass || IsA(obj, widgetClass);
}

// A screen, not a piece of one: nothing above it in the outer chain may be a
// user widget (the HUD's own tree is full of widgets named like menus).
bool IsTopLevelWidget(UObject* obj, UObject* widgetClass) {
    UObject* outer = obj->outer;
    for (int depth = 0; outer && depth < 8; ++depth) {
        if (IsUserWidget(outer, widgetClass)) return false;
        outer = outer->outer;
    }
    return true;
}

int ShiftTreeCanvases(UObject* tree, double margin) {
    auto canvasClass = FindClass("CanvasPanel");
    int canvases = 0;
    for (int32_t i = 0, n = ObjectCount(); i < n; ++i) {
        auto panel = ObjectAt(i);
        if (!panel || panel->outer != tree || !IsLive(panel) || IsDefaultOrArchetype(panel) || !IsLive(panel->cls))
            continue;
        if (!canvasClass || panel->cls != canvasClass) continue;
        std::string panelName = Name(panel);
        if (panelName == "EdgeMarkers") continue;
        std::vector<UObject*> children;
        if (!PanelChildren(panel, children)) continue;
        ++canvases;
        for (auto child : children) {
            auto slot = PropObject(child, "Slot");
            CanvasLayout layout{};
            bool fixed = slot && ReadLayout(slot, layout) && std::fabs(layout.minX - layout.maxX) < 0.0005f;
            if (!ShouldMove(Name(child), fixed)) continue;
            ShiftWidget(child, margin);
        }
    }
    return canvases;
}

void DumpWidgetLine(UObject* widget, int depth) {
    auto slot = PropObject(widget, "Slot");
    CanvasLayout layout{};
    bool hasLayout = slot && ReadLayout(slot, layout);
    std::string indent(static_cast<size_t>(depth) * 2, ' ');
    Log("menu: %s%-30s %-26s slot=%-18s anchors=%.3f,%.3f..%.3f,%.3f offsets=%.1f,%.1f,%.1f,%.1f",
        indent.c_str(), Name(widget).c_str(), Name(widget->cls).c_str(), slot ? Name(slot->cls).c_str() : "none",
        hasLayout ? layout.minX : 0.f, hasLayout ? layout.minY : 0.f, hasLayout ? layout.maxX : 0.f,
        hasLayout ? layout.maxY : 0.f, hasLayout ? layout.left : 0.f, hasLayout ? layout.top : 0.f,
        hasLayout ? layout.right : 0.f, hasLayout ? layout.bottom : 0.f);
}

// Walks widgets, following child user widgets through their WidgetTree.
void DumpWidgetTree(UObject* widget, int depth, int& count) {
    if (!IsLive(widget) || depth > 8 || count > 400) return;
    DumpWidgetLine(widget, depth);
    ++count;
    auto widgetClass = FindClass("UserWidget");
    std::vector<UObject*> children;
    if (IsUserWidget(widget, widgetClass)) {
        auto tree = PropObject(widget, "WidgetTree");
        auto root = tree ? PropObject(tree, "RootWidget") : nullptr;
        if (root && root != widget) PanelChildren(root, children);
    } else {
        PanelChildren(widget, children);
    }
    for (auto child : children) DumpWidgetTree(child, depth + 1, count);
}

void DumpMenuTree(UObject* root) {
    auto tree = PropObject(root, "WidgetTree");
    Log("menu: instance=%s class=%s tree=%s", FullName(root).c_str(), Name(root->cls).c_str(),
        tree ? "yes" : "no");
    if (!tree) return;
    auto widget = PropObject(tree, "RootWidget");
    if (!widget) {
        Log("menu: tree has no root widget");
        return;
    }
    int count = 0;
    DumpWidgetTree(widget, 0, count);
    Log("menu: %d widgets listed", count);
}

// Whether a canvas still covers the screen. A canvas without a canvas slot
// (the tree root, or the screen's SafeZone) inherits its parent's space.
bool CanvasSpansWidth(UObject* widget, bool inherited) {
    auto slot = PropObject(widget, "Slot");
    if (!slot || Name(slot->cls) != "CanvasPanelSlot") return inherited;
    CanvasLayout layout{};
    if (!ReadLayout(slot, layout)) return false;
    return layout.minX <= 0.001f && layout.maxX >= 0.999f;
}

// Recurses through a screen (following page user widgets into their trees) and
// collects the anchored children of its full-width canvases. Inside a canvas
// that does not span the screen (a tooltip, a list cell, the map itself) screen
// anchors no longer apply, so nothing there is touched. Walking costs a few
// ProcessEvent calls per panel, so it is done once and the result is reapplied.
// Text and box containers that span the screen are part of an options-style
// layout (title, breadcrumb, footer bars): constraining them is what centres
// the whole composition. Images/overlays are backgrounds or the controller
// diagram and must keep the full screen.
bool IsConstrainedStretched(UObject* widget) {
    if (!IsLive(widget->cls)) return false;
    const std::string cls = Name(widget->cls);
    // Text and lists that span the screen (a save/load title, the file list, an
    // options breadcrumb) are the composition itself. Box containers are left
    // alone: the map's legend is a full-width HorizontalBox and constraining it
    // overlapped its entries with the objective panel.
    return cls == "TextBlock" || cls == "ScrollBox" || cls == "ScaleBox";
}

// Pages whose layout is a full-screen container of boxes (inventory tabs, the
// challenges board): their pieces have no anchors to move, so they are slid.
bool PageIsBoxLayout(const std::string& cls) {
    return cls.find("InventoryPage") != std::string::npos || cls.find("Challenges") != std::string::npos;
}

// A nested page (save/load list, photo mode bars, inventory sub-pages) is a user
// widget inside another screen's tree that still fills the screen. Its own slot
// is what tells it apart from a panel, a card or a tab bar.
bool WidgetSpansScreen(UObject* widget) {
    auto slot = PropObject(widget, "Slot");
    if (!slot) return true; // tree root: it inherits its parent's space
    if (Name(slot->cls) != "CanvasPanelSlot") return false;
    CanvasLayout layout{};
    if (!ReadLayout(slot, layout)) return false;
    return layout.minX <= 0.001f && layout.maxX >= 0.999f;
}

void CollectScreen(UObject* widget, bool screenSpace, bool constrainStretched, int depth, int userDepth,
                   std::vector<UObject*>& out) {
    if (!IsLive(widget) || depth > 12) return;
    if (constrainStretched && IsLive(widget->cls) && Name(widget->cls) == "SafeZone") {
        if (g_cfg.discover) LogOnce("menu: zone slot=" + std::string(SlotClassName(widget)));
        // The zone itself becomes the HUD box; everything inside keeps its
        // relative layout instead of being moved piece by piece.
        out.push_back(widget);
        return;
    }
    auto widgetClass = FindClass("UserWidget");
    if (IsUserWidget(widget, widgetClass)) {
        // Only the screen's own page (map, inventory, journal, ...) is entered:
        // deeper user widgets are panels inside that page and keep their local
        // layout (a controller diagram, a marker card, a tooltip).
        if (g_cfg.discover) {
            auto slot = PropObject(widget, "Slot");
            LogOnce("menu: nested " + Name(widget->cls) + " depth=" + std::to_string(userDepth) +
                    " slot=" + (slot ? Name(slot->cls) : "none") +
                    " menu=" + (IsMenuClass(Name(widget->cls)) ? "1" : "0") +
                    " spans=" + (WidgetSpansScreen(widget) ? "1" : "0"));
        }
        if (!IsMenuClass(Name(widget->cls))) return;
        if (userDepth >= 1 && (userDepth >= 3 || !WidgetSpansScreen(widget))) return;
        if (g_cfg.discover && g_dumpedTrees.emplace(widget, true).second) DumpMenuTree(widget);
        if (PageIsBoxLayout(Name(widget->cls))) {
            ShiftWidget(widget, g_margin);
            return;
        }
        auto tree = PropObject(widget, "WidgetTree");
        auto root = tree ? PropObject(tree, "RootWidget") : nullptr;
        if (root && root != widget) {
            if (g_cfg.discover) {
                const size_t before = out.size();
                CollectScreen(root, screenSpace, constrainStretched, depth + 1, userDepth + 1, out);
                LogOnce("menu: page " + Name(widget->cls) + " targets=" +
                        std::to_string(out.size() - before));
            } else {
                CollectScreen(root, screenSpace, constrainStretched, depth + 1, userDepth + 1, out);
            }
        }
        return;
    }
    bool canvas = IsLive(widget->cls) && Name(widget->cls) == "CanvasPanel";
    bool space = screenSpace && (!canvas || CanvasSpansWidth(widget, screenSpace));
    std::vector<UObject*> children;
    if (!PanelChildren(widget, children)) return;
    for (auto child : children) {
        if (canvas && space) {
            auto slot = PropObject(child, "Slot");
            CanvasLayout layout{};
            bool hasLayout = slot && ReadLayout(slot, layout);
            bool fixed = hasLayout && std::fabs(layout.minX - layout.maxX) < 0.0005f;
            bool stretched = hasLayout && !fixed && layout.minX <= 0.001f && layout.maxX >= 0.999f;
            if (ShouldMove(Name(child), fixed) ||
                (stretched && constrainStretched && IsConstrainedStretched(child)))
                out.push_back(child);
        }
        CollectScreen(child, space, constrainStretched, depth + 1, userDepth, out);
    }
}

// Class name lookups are the expensive part of scanning GObjects (172k objects
// four times a second), so each class is classified once. The cache is a flat
// array indexed by the class name's FName index: a hash lookup per object was
// still costing ~10 ms a pass.
enum ClassKind : uint8_t { kClassUnknown = 0, kClassOther = 1, kClassMenu = 2 };
std::vector<uint8_t> g_classKind;

bool ClassIsMenu(UObject* cls) {
    if (!cls) return false;
    int32_t index = cls->name.index;
    if (index < 0) return false;
    if (static_cast<size_t>(index) >= g_classKind.size()) g_classKind.resize(index + 4096, kClassUnknown);
    uint8_t& kind = g_classKind[index];
    if (kind != kClassUnknown) return kind == kClassMenu;
    bool menu = false;
    if (IsLive(cls)) {
        std::string name = Name(cls);
        bool userWidget = name.size() > 2 && name[name.size() - 2] == '_' && name.back() == 'C';
        menu = userWidget && IsMenuClass(name);
    }
    kind = menu ? kClassMenu : kClassOther;
    return menu;
}

struct ScreenState {
    UObject* root = nullptr;
    std::string cls;
    std::vector<UObject*> targets;
    bool built = false;
    double nextBuild = 0;
};
std::unordered_map<UObject*, ScreenState> g_screens; // key: WidgetTree

// Options-style screens lay everything out inside one SafeZone widget. Moving
// their pieces one by one dragged the controller diagram along, so the zone is
// constrained as a whole instead: its anchors become the HUD box.
UObject* FindSafeZone(UObject* widget, int depth) {
    if (!IsLive(widget) || depth > 14) return nullptr;
    if (IsLive(widget->cls) && Name(widget->cls) == "SafeZone") return widget;
    auto widgetClass = FindClass("UserWidget");
    if (IsUserWidget(widget, widgetClass)) {
        auto tree = PropObject(widget, "WidgetTree");
        auto root = tree ? PropObject(tree, "RootWidget") : nullptr;
        if (!root || root == widget) return nullptr;
        return FindSafeZone(root, depth + 1);
    }
    std::vector<UObject*> children;
    if (!PanelChildren(widget, children)) return nullptr;
    for (auto child : children)
        if (auto zone = FindSafeZone(child, depth + 1)) return zone;
    return nullptr;
}

void BuildScreen(UObject* tree, UObject* root, const std::string& cls) {
    auto& state = g_screens[tree];
    state.root = root;
    state.cls = cls;
    state.targets.clear();
    // Options-style screens lay everything out inside one SafeZone widget, so
    // the zone is constrained as a whole. The rest only gets their stretched
    // text and lists constrained (see IsConstrainedStretched).
    UObject* zone = FindSafeZone(root, 0);
    if (zone) LogOnce("menu: safe zone constrained for " + cls);
    CollectScreen(root, true, true, 0, 0, state.targets);
    if (g_cfg.discover) Log("menu: built %s targets=%zu", cls.c_str(), state.targets.size());
    state.built = true;
    // A page can be created the moment it is opened (inventory, journal), so the
    // target list is refreshed often enough to catch it within a couple of
    // seconds without walking every screen at once.
    state.nextBuild = Now() + 2.0;
}

void TickMenus(double margin) {
    g_margin = margin;
    const double now = Now();
    LARGE_INTEGER freq{}, start{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    auto widgetClass = FindClass("UserWidget");

    // Discovery walks every object, which is ~10 ms of scattered reads; screens
    // are instantiated long before they are shown, so once a second is enough.
    // The cached targets are what keep a menu from showing its old layout.
    static double nextScan = 0;
    if (now >= nextScan) {
        nextScan = now + 1.0;
        UObject* lastClass = nullptr;
        bool lastMenu = false;
        ForEachLiveObject([&](UObject* obj) {
            if (obj->cls != lastClass) {
                lastClass = obj->cls;
                lastMenu = ClassIsMenu(obj->cls);
            }
            if (!IsA(obj, widgetClass) || IsDefaultOrArchetype(obj)) return;
            if (!IsTopLevelWidget(obj, widgetClass)) return;
            auto tree = PropObject(obj, "WidgetTree");
            if (!tree) return;
            // Discovery also lists (and dumps) screens we do not classify, so a
            // layer that is still on the monitor edge can be identified.
            if (g_cfg.discover) {
                static std::set<std::string> seen;
                if (seen.insert(Name(obj->cls)).second) Log("menu: top-level %s menu=%d", Name(obj->cls).c_str(), lastMenu ? 1 : 0);
                if (g_dumpedTrees.emplace(tree, true).second) DumpMenuTree(obj);
            }
            if (!lastMenu || g_screens.find(tree) != g_screens.end()) return;
            auto root = PropObject(tree, "RootWidget");
            if (!root) return;
            BuildScreen(tree, root, Name(obj->cls));
        });
    }

    // Reapply every tick from the cached targets: the game resets the slots when
    // it opens a screen, and waiting a full second made the centring visible as
    // a transition. Re-reading a slot is cheap; SetLayout only runs on a change.
    bool moved = false;
    for (auto& [tree, state] : g_screens) {
        if (!IsLive(tree) || !IsLive(state.root)) continue;
        for (auto target : state.targets)
            if (IsLive(target) && ShiftWidget(target, margin)) moved = true;
    }
    if (moved) LogOnce("menu: shifted");

    // A page can be rebuilt (tab change) after it was first walked: rewalk one
    // screen per pass so the cost stays spread out.
    static double nextWalk = 0;
    if (now >= nextWalk) {
        nextWalk = now + 0.25;
        for (auto& [tree, state] : g_screens) {
            if (now < state.nextBuild || !IsLive(state.root)) continue;
            BuildScreen(tree, state.root, state.cls);
            for (auto target : state.targets)
                if (IsLive(target)) ShiftWidget(target, margin);
            break;
        }
    }

    if (g_cfg.discover) {
        static double nextStats = 0;
        if (now >= nextStats) {
            nextStats = now + 10.0;
            LARGE_INTEGER end{};
            QueryPerformanceCounter(&end);
            size_t targets = 0;
            for (auto& [tree, state] : g_screens) targets += state.targets.size();
            Log("menu: tick %.2fms screens=%zu targets=%zu",
                (end.QuadPart - start.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart),
                g_screens.size(), targets);
        }
    }

    // Forget dead widgets so restore and the maps do not grow forever.
    static double nextClean = 0;
    if (now < nextClean) return;
    nextClean = now + 30;
    for (auto it = g_original.begin(); it != g_original.end();) {
        if (!IsLive(it->first)) {
            g_applied.erase(it->first);
            it = g_original.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = g_screens.begin(); it != g_screens.end();) {
        if (IsLive(it->first) && IsLive(it->second.root)) {
            ++it;
        } else {
            it = g_screens.erase(it);
        }
    }
}

void Tick() {
    if (!g_cfg.enabled) {
        if (!g_original.empty()) RestoreWidgets();
        return;
    }
    const double now = Now();
    static double nextTuning = 0;
    if (now >= nextTuning) {
        nextTuning = now + 2.0;
        LoadTuning();
    }

    // Recomputed once a second: it enumerates the game window, which is too
    // expensive for the 20 Hz menu pass below.
    static double fraction = 1.0;
    static double margin = 0.0;
    static double nextShape = 0;
    if (now >= nextShape) {
        nextShape = now + 1.0;
        fraction = HudWidthFraction();
        margin = (1.0 - fraction) / 2.0;
    }

    if (margin <= 0.0005) {
        // Box as wide as the screen (or wider): undo anything applied earlier,
        // so switching HudAspect live returns the game's own layout.
        if (!g_original.empty()) RestoreWidgets();
        static bool loggedOnce = false;
        if (!loggedOnce) {
            loggedOnce = true;
            Log("hud: screen is not wider than the HUD box (fraction %.3f); nothing to do", fraction);
        }
        return;
    }

    // Menus are reapplied 20 times a second: the game animates a screen in by
    // writing its slots every frame, so a slower pass showed the old layout for
    // a moment and then a jump. Reapplying is just a slot read unless the game
    // changed it.
    if (g_cfg.menus) TickMenus(margin);

    // The HUD itself only needs a pass a second.
    static double nextHud = 0;
    if (now < nextHud) return;
    nextHud = now + 1.0;
    auto hud = FindHud(now);
    static UObject* dumped = nullptr;
    if (hud && g_cfg.discover && dumped != hud) {
        dumped = hud;
        DumpTree(hud);
    }
    // The HUD is split across canvas panels: CoreElements holds the prompts and
    // notifications, CanvasWrapper holds the minimap / weapon / sound meter and
    // AccessibilityWrapper the accessibility layer. EdgeMarkers is a canvas of
    // off-screen markers and must keep true screen edges.
    if (!hud) return;
    auto tree = PropObject(hud, "WidgetTree");
    if (!tree) return;
    LogOnce("hud: canvases processed=" + std::to_string(ShiftTreeCanvases(tree, margin)));
}

// ---- Engine bootstrap --------------------------------------------------------------------------
void RunOnGameThread() {
    const double now = Now();
    if (!g_ready && !g_failed) {
        std::string diag;
        if (!InitNames(diag)) {
            Log("FATAL: %s", diag.c_str());
            g_failed = true;
            return;
        }
        Log("%s", diag.c_str());
        if (!DetectPropertyOffsetField(diag)) {
            Log("FATAL: %s", diag.c_str());
            g_failed = true;
            return;
        }
        Log("%s", diag.c_str());
        g_ready = true;
        g_nextTick = now;
    }
    if (g_ready && now >= g_nextTick) {
        g_nextTick = now + 0.05;
        Tick();
    }
}

void HookedProcessEvent(UObject* obj, UObject* fn, void* parms) {
    DWORD thread = GetCurrentThreadId();
    DWORD unset = 0;
    g_gameThread.compare_exchange_strong(unset, thread);
    if (thread == g_gameThread.load() && !g_inTick.exchange(true)) {
        RunOnGameThread();
        g_inTick = false;
    }
    g.processEvent(obj, fn, parms);
}

bool InstallHook(uint8_t* target) {
    if (std::memcmp(target, kPrologue, sizeof kPrologue) != 0) {
        Log("FATAL: ProcessEvent prologue mismatch; refusing to hook");
        return false;
    }
    auto trampoline = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!trampoline) return false;
    std::memcpy(trampoline, target, sizeof kPrologue);
    uint8_t jmp[14] = {0xFF, 0x25, 0, 0, 0, 0};
    auto back = reinterpret_cast<uint64_t>(target + sizeof kPrologue);
    std::memcpy(jmp + 6, &back, 8);
    std::memcpy(trampoline + sizeof kPrologue, jmp, sizeof jmp);
    g.processEvent = reinterpret_cast<ProcessEventFn>(trampoline);

    uint8_t patch[sizeof kPrologue];
    std::memset(patch, 0x90, sizeof patch);
    auto hook = reinterpret_cast<uint64_t>(&HookedProcessEvent);
    std::memcpy(jmp + 6, &hook, 8);
    std::memcpy(patch, jmp, sizeof jmp);
    DWORD old = 0;
    if (!VirtualProtect(target, sizeof patch, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(target, patch, sizeof patch);
    VirtualProtect(target, sizeof patch, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, sizeof patch);
    return true;
}

LONG CALLBACK LogFatalException(EXCEPTION_POINTERS* info) {
    DWORD code = info->ExceptionRecord->ExceptionCode;
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_STACK_OVERFLOW:
    case 0xC0000409:
    case 0xC0000420: break;
    default: return EXCEPTION_CONTINUE_SEARCH;
    }
    auto at = reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress);
    Log("fault: exception 0x%08lx at DaysGone.exe+0x%llx", code,
        static_cast<unsigned long long>(at - g.imageBase));
    return EXCEPTION_CONTINUE_SEARCH;
}

void Start() {
    if (InterlockedExchange(&g_started, 1)) return;
    wchar_t path[MAX_PATH] = L"";
    DWORD n = GetModuleFileNameW(g_self, path, MAX_PATH);
    g_basePath.assign(path, n);
    if (auto slash = g_basePath.find_last_of(L"\\/"); slash != std::wstring::npos) {
        g_basePath.resize(slash);
        g_basePath += L"\\DaysGoneHud";
    }

    AddVectoredExceptionHandler(0, LogFatalException);
    LogOpen(g_basePath + L".log");
    Log("Days Gone centered HUD: starting");

    g.imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g.imageBase);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g.imageBase + dos->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp || nt->OptionalHeader.SizeOfImage != kExpectedImageSize) {
        Log("FATAL: unsupported DaysGone.exe (timestamp 0x%lx, size 0x%lx); mod disabled",
            nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage);
        return;
    }
    LoadConfig();
    g.objectArray = reinterpret_cast<uint8_t*>(g.imageBase + kObjectArrayRva);
    if (!InstallHook(reinterpret_cast<uint8_t*>(g.imageBase + kProcessEventRva))) {
        Log("FATAL: could not install the ProcessEvent hook");
        return;
    }
    Log("ProcessEvent hook installed");
}

} // namespace

// ---- version.dll proxy -------------------------------------------------------------------------
namespace {
HMODULE RealVersion() {
    static HMODULE module = nullptr;
    if (!module) {
        wchar_t path[MAX_PATH] = L"";
        UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (n && n + 12 < MAX_PATH) {
            wcscat_s(path, L"\\version.dll");
            module = LoadLibraryW(path);
        }
    }
    return module;
}

template <typename T> T Real(const char* name) {
    auto module = RealVersion();
    return module ? reinterpret_cast<T>(GetProcAddress(module, name)) : nullptr;
}
} // namespace

extern "C" {

DWORD WINAPI ProxyGetFileVersionInfoSizeW(LPCWSTR file, LPDWORD handle) {
    using Fn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    static Fn fn = Real<Fn>("GetFileVersionInfoSizeW");
    return fn ? fn(file, handle) : 0;
}
BOOL WINAPI ProxyGetFileVersionInfoW(LPCWSTR file, DWORD handle, DWORD len, LPVOID data) {
    using Fn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    static Fn fn = Real<Fn>("GetFileVersionInfoW");
    return fn ? fn(file, handle, len, data) : FALSE;
}
BOOL WINAPI ProxyVerQueryValueW(LPCVOID block, LPCWSTR sub, LPVOID* buffer, PUINT len) {
    using Fn = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
    static Fn fn = Real<Fn>("VerQueryValueW");
    return fn ? fn(block, sub, buffer, len) : FALSE;
}
DWORD WINAPI ProxyGetFileVersionInfoSizeA(LPCSTR file, LPDWORD handle) {
    using Fn = DWORD(WINAPI*)(LPCSTR, LPDWORD);
    static Fn fn = Real<Fn>("GetFileVersionInfoSizeA");
    return fn ? fn(file, handle) : 0;
}
BOOL WINAPI ProxyGetFileVersionInfoA(LPCSTR file, DWORD handle, DWORD len, LPVOID data) {
    using Fn = BOOL(WINAPI*)(LPCSTR, DWORD, DWORD, LPVOID);
    static Fn fn = Real<Fn>("GetFileVersionInfoA");
    return fn ? fn(file, handle, len, data) : FALSE;
}
BOOL WINAPI ProxyVerQueryValueA(LPCVOID block, LPCSTR sub, LPVOID* buffer, PUINT len) {
    using Fn = BOOL(WINAPI*)(LPCVOID, LPCSTR, LPVOID*, PUINT);
    static Fn fn = Real<Fn>("VerQueryValueA");
    return fn ? fn(block, sub, buffer, len) : FALSE;
}
DWORD WINAPI ProxyVerLanguageNameA(DWORD lang, LPSTR buffer, DWORD size) {
    using Fn = DWORD(WINAPI*)(DWORD, LPSTR, DWORD);
    static Fn fn = Real<Fn>("VerLanguageNameA");
    return fn ? fn(lang, buffer, size) : 0;
}
DWORD WINAPI ProxyVerLanguageNameW(DWORD lang, LPWSTR buffer, DWORD size) {
    using Fn = DWORD(WINAPI*)(DWORD, LPWSTR, DWORD);
    static Fn fn = Real<Fn>("VerLanguageNameW");
    return fn ? fn(lang, buffer, size) : 0;
}
DWORD WINAPI ProxyVerFindFileA(DWORD flags, LPCSTR file, LPCSTR winDir, LPCSTR appDir, LPSTR curDir,
                               PUINT curLen, LPSTR destDir, PUINT destLen) {
    using Fn = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT, LPSTR, PUINT);
    static Fn fn = Real<Fn>("VerFindFileA");
    return fn ? fn(flags, file, winDir, appDir, curDir, curLen, destDir, destLen) : 0;
}
DWORD WINAPI ProxyVerFindFileW(DWORD flags, LPCWSTR file, LPCWSTR winDir, LPCWSTR appDir, LPWSTR curDir,
                               PUINT curLen, LPWSTR destDir, PUINT destLen) {
    using Fn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT, LPWSTR, PUINT);
    static Fn fn = Real<Fn>("VerFindFileW");
    return fn ? fn(flags, file, winDir, appDir, curDir, curLen, destDir, destLen) : 0;
}
DWORD WINAPI ProxyVerInstallFileA(DWORD flags, LPCSTR srcFile, LPCSTR destFile, LPCSTR srcDir, LPCSTR destDir,
                                  LPSTR tmpFile, PUINT tmpLen) {
    using Fn = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT);
    static Fn fn = Real<Fn>("VerInstallFileA");
    return fn ? fn(flags, srcFile, destFile, srcDir, destDir, tmpFile, tmpLen) : 0;
}
DWORD WINAPI ProxyVerInstallFileW(DWORD flags, LPCWSTR srcFile, LPCWSTR destFile, LPCWSTR srcDir,
                                  LPCWSTR destDir, LPWSTR tmpFile, PUINT tmpLen) {
    using Fn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT);
    static Fn fn = Real<Fn>("VerInstallFileW");
    return fn ? fn(flags, srcFile, destFile, srcDir, destDir, tmpFile, tmpLen) : 0;
}
DWORD WINAPI ProxyGetFileVersionInfoSizeExA(DWORD flags, LPCSTR file, LPDWORD handle) {
    using Fn = DWORD(WINAPI*)(DWORD, LPCSTR, LPDWORD);
    static Fn fn = Real<Fn>("GetFileVersionInfoSizeExA");
    return fn ? fn(flags, file, handle) : 0;
}
DWORD WINAPI ProxyGetFileVersionInfoSizeExW(DWORD flags, LPCWSTR file, LPDWORD handle) {
    using Fn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPDWORD);
    static Fn fn = Real<Fn>("GetFileVersionInfoSizeExW");
    return fn ? fn(flags, file, handle) : 0;
}
BOOL WINAPI ProxyGetFileVersionInfoExA(DWORD flags, LPCSTR file, DWORD handle, DWORD len, LPVOID data) {
    using Fn = BOOL(WINAPI*)(DWORD, LPCSTR, DWORD, DWORD, LPVOID);
    static Fn fn = Real<Fn>("GetFileVersionInfoExA");
    return fn ? fn(flags, file, handle, len, data) : FALSE;
}
BOOL WINAPI ProxyGetFileVersionInfoExW(DWORD flags, LPCWSTR file, DWORD handle, DWORD len, LPVOID data) {
    using Fn = BOOL(WINAPI*)(DWORD, LPCWSTR, DWORD, DWORD, LPVOID);
    static Fn fn = Real<Fn>("GetFileVersionInfoExW");
    return fn ? fn(flags, file, handle, len, data) : FALSE;
}
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = instance;
        DisableThreadLibraryCalls(instance);
        Start();
    } else if (reason == DLL_PROCESS_DETACH && reserved) {
        LogIfFree("process: exiting");
    }
    return TRUE;
}
