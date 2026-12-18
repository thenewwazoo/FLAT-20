# carate.py NAME [RATE]: a Core Audio device's nominal sample rate (read, or set)
import ctypes, ctypes.util, sys, struct
CA = ctypes.cdll.LoadLibrary(ctypes.util.find_library("CoreAudio"))
CF = ctypes.cdll.LoadLibrary(ctypes.util.find_library("CoreFoundation"))
def fcc(s): return struct.unpack(">I", s.encode())[0]
class Addr(ctypes.Structure): _fields_ = [("sel", ctypes.c_uint32), ("scope", ctypes.c_uint32), ("elem", ctypes.c_uint32)]
SYS, GLOB = 1, fcc("glob")
def get(obj, sel, size, buf):
    a = Addr(sel, GLOB, 0); n = ctypes.c_uint32(size)
    r = CA.AudioObjectGetPropertyData(obj, ctypes.byref(a), 0, None, ctypes.byref(n), buf); return r, n.value
a = Addr(fcc("dev#"), GLOB, 0); n = ctypes.c_uint32(0)
CA.AudioObjectGetPropertyDataSize(SYS, ctypes.byref(a), 0, None, ctypes.byref(n))
ids = (ctypes.c_uint32 * (n.value // 4))(); get(SYS, fcc("dev#"), n.value, ids)
CF.CFStringGetCString.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_long, ctypes.c_uint32]
for d in ids:
    s = ctypes.c_void_p(); get(d, fcc("lnam"), 8, ctypes.byref(s))
    b = ctypes.create_string_buffer(256); CF.CFStringGetCString(s, b, 256, 0x08000100)
    if sys.argv[1].lower() in b.value.decode().lower():
        if len(sys.argv) > 2:
            v = ctypes.c_double(float(sys.argv[2])); aa = Addr(fcc("nsrt"), GLOB, 0)
            print("set rc", CA.AudioObjectSetPropertyData(d, ctypes.byref(aa), 0, None, 8, ctypes.byref(v)))
        v = ctypes.c_double(); get(d, fcc("nsrt"), 8, ctypes.byref(v)); print(b.value.decode(), v.value)
