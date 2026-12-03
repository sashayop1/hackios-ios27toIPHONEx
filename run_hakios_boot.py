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

print("[*] Waiting for PongoOS device (0x05ac:0x4141)...")
dev = None
while not dev:
    dev = lib.libusb_open_device_with_vid_pid(ctx, 0x05AC, 0x4141)
    if dev:
        break
    time.sleep(0.5)

assert dev, "PongoOS device not found"
lib.libusb_claim_interface(dev, 0)
print("[+] Connected to PongoOS!")

def pongo_drain():
    buf = ctypes.create_string_buffer(4096)
    while True:
        r = lib.libusb_control_transfer(dev, 0xA1, 1, 0, 0, buf, 4096, 50)
        if r <= 0:
            break

def pongo_cmd(cmd_str, timeout=20.0):
    pongo_drain()
    raw = (cmd_str + "\n").encode("ascii")
    buf = ctypes.create_string_buffer(raw, len(raw))
    rc = lib.libusb_control_transfer(dev, 0x21, 3, 0, 0, buf, len(raw), 5000)
    if rc < 0 and not cmd_str.startswith("boot"):
        raise RuntimeError(f"Pongo command failed ({cmd_str}): {rc}")
    
    if cmd_str.startswith("boot"):
        return ""

    out = []
    in_prog = ctypes.create_string_buffer(1)
    stdout_buf = ctypes.create_string_buffer(4096)
    start_t = time.time()
    
    while time.time() - start_t < timeout:
        rc = lib.libusb_control_transfer(dev, 0xA1, 2, 0, 0, in_prog, 1, 5000)
        if rc < 0:
            break
        r2 = lib.libusb_control_transfer(dev, 0xA1, 1, 0, 0, stdout_buf, 4096, 5000)
        if r2 > 0:
            txt = stdout_buf.raw[:r2].decode("utf-8", errors="replace")
            for ln in txt.splitlines():
                if ln.strip():
                    out.append(ln.strip())
                    print(f"  [pongo] {ln.strip()}", flush=True)
        if in_prog.raw[0] == 0:
            break
        time.sleep(0.05)
        
    lib.libusb_control_transfer(dev, 0x21, 4, 0xFFFF, 0, None, 0, 5000)
    return "\n".join(out)

def upload_data(data, name="file"):
    pongo_drain()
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

# 0. Check initial bootargs
print("[*] Stock bootargs structure:")
pongo_cmd("bootargs")

# 1. Upload and load hakios_helper.bin
print("[*] Uploading hakios_helper.bin...")
mod_data = open("hakios_helper.bin", "rb").read()
upload_data(mod_data, "hakios_helper.bin")
print("[*] Executing modload...")
pongo_cmd("modload")

# 2. Upload HakiOS ARM64 kernel
kernel_path = "xnu-12377-hakios/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837"
kdata = open(kernel_path, "rb").read()
upload_data(kdata, "mach.development.bcm2837")

# 3. Execute kload to install kernel safely at 0x802000000
print("[*] Executing kload to install HakiOS arm64 kernel...")
pongo_cmd("kload", timeout=15.0)

# 4. Set boot arguments
boot_args = "-v debug=0x14e cpus=1 amfi_get_out_of_my_way=1 cs_enforcement_disable=1 launchd_unsecure_cache=1"
print(f"[*] Setting boot arguments: {boot_args}")
pongo_cmd(f"xargs {boot_args}")

# 5. Enable Framebuffer
print("[*] Enabling Framebuffer (xfb)...")
pongo_cmd("xfb")

# 6. Check final bootargs
print("[*] Final bootargs structure before jump:")
pongo_cmd("bootargs")

# 7. Boot HakiOS!
print("\n[🚀] Booting HakiOS ARM64 XNU Kernel on iPhone X...")
raw = b"bootux\n"
buf = ctypes.create_string_buffer(raw, len(raw))
lib.libusb_control_transfer(dev, 0x21, 3, 0, 0, buf, len(raw), 5000)

print("[+] bootux command transmitted! iPhone X display should now render HakiOS Darwin kernel boot sequence.")
sys.exit(0)
