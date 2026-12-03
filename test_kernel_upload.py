import ctypes, os, struct, time, sys

lib = None
for cand in ("/opt/homebrew/lib/libusb-1.0.dylib", "/usr/local/lib/libusb-1.0.dylib"):
    if os.path.isfile(cand):
        lib = ctypes.CDLL(cand)
        break

assert lib, "libusb not found"

lib.libusb_init.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
lib.libusb_init.restype = ctypes.c_int
lib.libusb_exit.argtypes = [ctypes.c_void_p]
lib.libusb_open_device_with_vid_pid.argtypes = [ctypes.c_void_p, ctypes.c_uint16, ctypes.c_uint16]
lib.libusb_open_device_with_vid_pid.restype = ctypes.c_void_p
lib.libusb_claim_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
lib.libusb_claim_interface.restype = ctypes.c_int
lib.libusb_release_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
lib.libusb_close.argtypes = [ctypes.c_void_p]
lib.libusb_control_transfer.argtypes = [
    ctypes.c_void_p, ctypes.c_uint8, ctypes.c_uint8, ctypes.c_uint16,
    ctypes.c_uint16, ctypes.c_char_p, ctypes.c_uint16, ctypes.c_uint,
]
lib.libusb_control_transfer.restype = ctypes.c_int
lib.libusb_bulk_transfer.argtypes = [
    ctypes.c_void_p, ctypes.c_uint8, ctypes.c_char_p, ctypes.c_int,
    ctypes.POINTER(ctypes.c_int), ctypes.c_uint,
]
lib.libusb_bulk_transfer.restype = ctypes.c_int

ctx = ctypes.c_void_p()
lib.libusb_init(ctypes.byref(ctx))
dev = lib.libusb_open_device_with_vid_pid(ctx, 0x05AC, 0x4141)
assert dev, "No pongo"
lib.libusb_claim_interface(dev, 0)

def cmd(c):
    raw = (c + "\n").encode("ascii")
    buf = ctypes.create_string_buffer(raw, len(raw))
    lib.libusb_control_transfer(dev, 0x21, 3, 0, 0, buf, len(raw), 5000)
    time.sleep(0.1)
    out = ""
    for _ in range(3):
        sbuf = ctypes.create_string_buffer(4096)
        r = lib.libusb_control_transfer(dev, 0xA1, 1, 0, 0, sbuf, 4096, 5000)
        if r > 0:
            out += sbuf.raw[:r].decode("utf-8", errors="replace")
        time.sleep(0.05)
    return out.strip()

kernel_file = "ios27/kernelcache.arm64.im4p"
kdata = open(kernel_file, "rb").read()
total_len = len(kdata)
print(f"[*] Kernel size: {total_len} bytes ({total_len / 1024 / 1024:.2f} MB)")

# Set upload size
sz_buf = ctypes.create_string_buffer(struct.pack("<I", total_len), 4)
rc = lib.libusb_control_transfer(dev, 0x21, 1, 0, 0, sz_buf, 4, 5000)
print(f"[*] Upload init control transfer rc: {rc}")

chunk_size = 512 * 1024 # 512 KB chunks
sent = 0
xfer = ctypes.c_int(0)

start_time = time.time()
while sent < total_len:
    chunk = kdata[sent : sent + chunk_size]
    cbuf = ctypes.create_string_buffer(chunk, len(chunk))
    rc = lib.libusb_bulk_transfer(dev, 0x02, cbuf, len(chunk), ctypes.byref(xfer), 10000)
    if rc != 0:
        print(f"[!] Bulk transfer error at offset {sent}: rc={rc}")
        break
    sent += xfer.value
    pct = (sent / total_len) * 100
    sys.stdout.write(f"\r[*] Uploading: {sent}/{total_len} bytes ({pct:.1f}%)")
    sys.stdout.flush()

elapsed = time.time() - start_time
print(f"\n[+] Upload completed in {elapsed:.2f} seconds ({total_len / elapsed / 1024 / 1024:.2f} MB/s)")

print("[*] Enabling Framebuffer (xfb)...")
res_xfb = cmd("xfb")
print("xfb response:", res_xfb)

lib.libusb_release_interface(dev, 0)
lib.libusb_close(dev)
lib.libusb_exit(ctx)
