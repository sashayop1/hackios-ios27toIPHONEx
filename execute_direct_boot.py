#!/usr/bin/env python3
import ctypes, os, struct, time, sys

for cand in ("/opt/homebrew/lib/libusb-1.0.dylib", "/usr/local/lib/libusb-1.0.dylib"):
    if os.path.isfile(cand):
        lib = ctypes.CDLL(cand)
        break
else:
    raise RuntimeError("libusb not found")

lib.libusb_init.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
lib.libusb_init.restype = ctypes.c_int
lib.libusb_exit.argtypes = [ctypes.c_void_p]
lib.libusb_open_device_with_vid_pid.argtypes = [ctypes.c_void_p, ctypes.c_uint16, ctypes.c_uint16]
lib.libusb_open_device_with_vid_pid.restype = ctypes.c_void_p
lib.libusb_claim_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
lib.libusb_claim_interface.restype = ctypes.c_int
lib.libusb_release_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
lib.libusb_release_interface.restype = ctypes.c_int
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
assert dev, "PongoOS device (0x05ac:0x4141) not found!"
lib.libusb_claim_interface(dev, 0)
print("[+] Successfully claimed PongoOS USB interface!")

def cmd(c, timeout=10.0):
    # drain FIFO
    sbuf = ctypes.create_string_buffer(4096)
    while True:
        r = lib.libusb_control_transfer(dev, 0xA1, 1, 0, 0, sbuf, 4096, 50)
        if r <= 0:
            break
            
    raw = (c + "\n").encode("ascii")
    buf = ctypes.create_string_buffer(raw, len(raw))
    lib.libusb_control_transfer(dev, 0x21, 3, 0, 0, buf, len(raw), 5000)
    time.sleep(0.15)
    
    out = ""
    start_t = time.time()
    while time.time() - start_t < timeout:
        r = lib.libusb_control_transfer(dev, 0xA1, 1, 0, 0, sbuf, 4096, 500)
        if r > 0:
            out += sbuf.raw[:r].decode("utf-8", errors="replace")
            if "pongoOS>" in out:
                break
        time.sleep(0.05)
    return out.strip()

def upload_data(data, name="file"):
    sbuf = ctypes.create_string_buffer(4096)
    while True:
        r = lib.libusb_control_transfer(dev, 0xA1, 1, 0, 0, sbuf, 4096, 50)
        if r <= 0:
            break

    total = len(data)
    print(f"[*] Uploading {name} ({total} bytes, {total / 1024 / 1024:.2f} MB)...")
    sz_buf = ctypes.create_string_buffer(struct.pack("<I", total), 4)
    rc = lib.libusb_control_transfer(dev, 0x21, 1, 0, 0, sz_buf, 4, 5000)
    if rc < 0:
        raise RuntimeError(f"Control transfer failed: {rc}")
    
    chunk_size = 512 * 1024
    sent = 0
    xfer = ctypes.c_int(0)
    start_t = time.time()
    while sent < total:
        chunk = data[sent : sent + chunk_size]
        cbuf = ctypes.create_string_buffer(chunk, len(chunk))
        rc = lib.libusb_bulk_transfer(dev, 0x02, cbuf, len(chunk), ctypes.byref(xfer), 10000)
        if rc != 0:
            raise RuntimeError(f"Bulk transfer failed at offset {sent}: rc={rc}")
        sent += xfer.value
        pct = (sent / total) * 100
        sys.stdout.write(f"\r  [{name}] {sent}/{total} bytes ({pct:.1f}%)")
        sys.stdout.flush()
    elapsed = time.time() - start_t
    print(f"\n[+] {name} uploaded in {elapsed:.2f}s ({total / elapsed / 1024 / 1024:.2f} MB/s)")

# 1. Upload HakiOS ARM64 kernel
kernel_path = "xnu-12377-hakios/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837"
kdata = open(kernel_path, "rb").read()
upload_data(kdata, "mach.development.bcm2837")

# 2. Execute kload
print("[*] Executing kload...")
res_kload = cmd("kload", timeout=15.0)
print(f"[+] kload response:\n{res_kload}")

# 3. Set xargs
boot_args = "-v debug=0x14e cpus=1 rd=md0 amfi_get_out_of_my_way=1 cs_enforcement_disable=1 launchd_unsecure_cache=1"
print(f"[*] Setting boot arguments: {boot_args}")
res_xargs = cmd(f"xargs {boot_args}")
print(f"[+] xargs response:\n{res_xargs}")

# 4. Enable Framebuffer
print("[*] Enabling Framebuffer (xfb)...")
res_xfb = cmd("xfb")
print(f"[+] xfb response:\n{res_xfb}")

# 5. Verify bootargs
print("[*] Final bootargs structure:")
print(cmd("bootargs"))

# 6. Boot!
print("\n[🚀] Booting HakiOS ARM64 XNU Kernel on iPhone X via bootx...")
raw = b"bootx\n"
buf = ctypes.create_string_buffer(raw, len(raw))
lib.libusb_control_transfer(dev, 0x21, 3, 0, 0, buf, len(raw), 5000)

time.sleep(0.1)
sbuf = ctypes.create_string_buffer(4096)
for _ in range(5):
    r = lib.libusb_control_transfer(dev, 0xA1, 1, 0, 0, sbuf, 4096, 500)
    if r > 0:
        print("[pongoOS]", sbuf.raw[:r].decode("utf-8", errors="replace").strip())
    time.sleep(0.05)

print("[+] bootx command transmitted! iPhone X display is now handing over to Darwin 27 kernel.")
lib.libusb_release_interface(dev, 0)
lib.libusb_close(dev)
lib.libusb_exit(ctx)
sys.exit(0)
