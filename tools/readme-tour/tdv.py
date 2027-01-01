"""A TDV 2200/9 S terminal in memory: give it bytes, read its text, get its picture."""
import ctypes,os
class Tdv:
    def __init__(s):
        s.l=ctypes.CDLL(os.path.join(os.path.dirname(os.path.abspath(__file__)),'terminal_shim.so'));s.l.s_text.restype=ctypes.c_size_t;s.l.s_reply.restype=ctypes.c_size_t
        s.l.s_feed.argtypes=[ctypes.c_char_p,ctypes.c_size_t];s.l.s_text.argtypes=[ctypes.c_char_p,ctypes.c_size_t];s.l.s_open()
    def feed(s,d):
        s.l.s_feed(d,len(d));b=ctypes.create_string_buffer(65536);n=s.l.s_reply(b);return b.raw[:n]
    def text(s):
        b=ctypes.create_string_buffer(20000);s.l.s_text(b,20000);return b.value.decode('utf8','replace')
    def image(s,sx=1,sy=1,ms=0):
        from PIL import Image
        w=ctypes.c_int();h=ctypes.c_int();s.l.s_size(sx,sy,ctypes.byref(w),ctypes.byref(h))
        b=ctypes.create_string_buffer(w.value*h.value*4);s.l.s_paint(b,w,h,sx,sy,ms)
        return Image.frombuffer('RGBA',(w.value,h.value),b.raw,'raw','RGBA',0,1).convert('RGB')
