"""Drive Days Gone in the background: post keys to its window and capture it.

Nothing here calls SetForegroundWindow; the game keeps rendering behind the
user's windows. Requires Build 19221447 and the mod's version.dll installed.

Usage:
  python tools/game.py info
  python tools/game.py key 13          # VK_RETURN
  python tools/game.py key 27          # VK_ESCAPE
  python tools/game.py shot path.png
"""
import ctypes
import sys

try:
    ctypes.windll.shcore.SetProcessDpiAwareness(2)
except Exception:
    try:
        ctypes.windll.user32.SetProcessDPIAware()
    except Exception:
        pass

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
kernel32 = ctypes.windll.kernel32
WM_KEYDOWN, WM_KEYUP = 0x0100, 0x0101
PW_RENDERFULLCONTENT = 2
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


class RECT(ctypes.Structure):
    _fields_ = [("left", ctypes.c_long), ("top", ctypes.c_long),
                ("right", ctypes.c_long), ("bottom", ctypes.c_long)]


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [("biSize", ctypes.c_uint32), ("biWidth", ctypes.c_int32),
                ("biHeight", ctypes.c_int32), ("biPlanes", ctypes.c_uint16),
                ("biBitCount", ctypes.c_uint16), ("biCompression", ctypes.c_uint32),
                ("biSizeImage", ctypes.c_uint32), ("biXPelsPerMeter", ctypes.c_int32),
                ("biYPelsPerMeter", ctypes.c_int32), ("biClrUsed", ctypes.c_uint32),
                ("biClrImportant", ctypes.c_uint32)]


class BITMAPINFO(ctypes.Structure):
    _fields_ = [("bmiHeader", BITMAPINFOHEADER), ("bmiColors", ctypes.c_uint32 * 3)]


def _exe_name(pid):
    handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not handle:
        return ""
    buffer = ctypes.create_unicode_buffer(1024)
    size = ctypes.c_uint32(1024)
    kernel32.QueryFullProcessImageNameW(handle, 0, buffer, ctypes.byref(size))
    kernel32.CloseHandle(handle)
    return buffer.value


def _windows():
    found = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)
    def callback(hwnd, _):
        length = user32.GetWindowTextLengthW(hwnd)
        if length:
            title = ctypes.create_unicode_buffer(length + 1)
            user32.GetWindowTextW(hwnd, title, length + 1)
            if title.value == "Days Gone":
                pid = ctypes.c_uint32()
                user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
                found.append((hwnd, pid.value, _exe_name(pid.value)))
        return True

    user32.EnumWindows(callback, 0)
    return [w for w in found if w[2].lower().endswith("daysgone.exe")]


def hwnd():
    windows = _windows()
    if not windows:
        raise SystemExit("Days Gone window not found")
    return windows[0][0]


def client_rect():
    handle = hwnd()
    rect = RECT()
    if not user32.GetClientRect(handle, ctypes.byref(rect)):
        raise SystemExit("GetClientRect failed")
    return rect.right - rect.left, rect.bottom - rect.top


def key(vk):
    handle = hwnd()
    user32.PostMessageW(handle, WM_KEYDOWN, vk, 0)
    user32.PostMessageW(handle, WM_KEYUP, vk, 0)


def shot(path):
    from PIL import Image
    handle = hwnd()
    width, height = client_rect()
    if width <= 0 or height <= 0:
        raise SystemExit("empty window")

    window_dc = user32.GetWindowDC(handle)
    memory_dc = gdi32.CreateCompatibleDC(window_dc)
    bitmap = gdi32.CreateCompatibleBitmap(window_dc, width, height)
    gdi32.SelectObject(memory_dc, bitmap)
    ok = user32.PrintWindow(handle, memory_dc, PW_RENDERFULLCONTENT)

    info = BITMAPINFO()
    info.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    info.bmiHeader.biWidth = width
    info.bmiHeader.biHeight = -height
    info.bmiHeader.biPlanes = 1
    info.bmiHeader.biBitCount = 32
    buffer = ctypes.create_string_buffer(width * height * 4)
    gdi32.GetDIBits(memory_dc, bitmap, 0, height, buffer, ctypes.byref(info), 0)
    image = Image.frombuffer("RGBA", (width, height), buffer, "raw", "BGRA", 0, 1).convert("RGB")
    image.save(path)

    gdi32.DeleteObject(bitmap)
    gdi32.DeleteDC(memory_dc)
    user32.ReleaseDC(handle, window_dc)
    if not ok:
        print("warning: PrintWindow returned 0; the image may be black", file=sys.stderr)


if __name__ == "__main__":
    command = sys.argv[1] if len(sys.argv) > 1 else "info"
    if command == "key":
        key(int(sys.argv[2], 0))
    elif command == "shot":
        shot(sys.argv[2])
    else:
        windows = _windows()
        print("windows:", windows)
        if windows:
            print("client:", client_rect())
            print("foreground:", user32.GetForegroundWindow())
