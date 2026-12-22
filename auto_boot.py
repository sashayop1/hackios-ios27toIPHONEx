#!/usr/bin/env python3
import ctypes, os, struct, time, sys, subprocess

os.chdir(os.path.dirname(os.path.abspath(__file__)))

for cand in ("/opt/homebrew/lib/libusb-1.0.dylib", "/usr/local/lib/libusb-1.0.dylib"):
    if os.path.isfile(cand):
        lib = ctypes.CDLL(cand)
        break
else:
    raise RuntimeError("libusb not found")

lib.libusb_init.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
lib.libusb_init.restype = ctypes.c_int
lib.libusb_exit.argtypes = [ctypes.c_void_p]
lib.libusb_set_debug.argtypes = [ctypes.c_void_p, ctypes.c_int]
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
lib.libusb_clear_halt.argtypes = [ctypes.c_void_p, ctypes.c_ubyte]
lib.libusb_clear_halt.restype = ctypes.c_int
lib.libusb_reset_device.argtypes = [ctypes.c_void_p]
lib.libusb_reset_device.restype = ctypes.c_int
lib.libusb_bulk_transfer.argtypes = [
    ctypes.c_void_p, ctypes.c_uint8, ctypes.c_char_p, ctypes.c_int,
    ctypes.POINTER(ctypes.c_int), ctypes.c_uint,
]
lib.libusb_bulk_transfer.restype = ctypes.c_int

def check_mode(ctx):
    # Check DFU first
    h = lib.libusb_open_device_with_vid_pid(ctx, 0x05ac, 0x1227)
    if h:
        lib.libusb_close(h)
        return "DFU", 0x1227

    # Check PongoOS and test if alive
    h = lib.libusb_open_device_with_vid_pid(ctx, 0x05ac, 0x4141)
    if h:
        lib.libusb_claim_interface(h, 0)
        raw = b"\n"
        buf = ctypes.create_string_buffer(raw, len(raw))
        rc = lib.libusb_control_transfer(h, 0x21, 3, 0, 0, buf, len(raw), 500)
        lib.libusb_release_interface(h, 0)
        lib.libusb_close(h)
        if rc >= 0:
            return "PongoOS", 0x4141

    # Check Recovery
    h = lib.libusb_open_device_with_vid_pid(ctx, 0x05ac, 0x1281)
    if h:
        lib.libusb_close(h)
        return "Recovery", 0x1281

    return None, None

ctx = ctypes.c_void_p()
lib.libusb_init(ctypes.byref(ctx))

print("[*] Waiting for iPhone X in DFU (0x1227) or PongoOS (0x4141)...")
mode, pid = None, None
reported_rec = False
while True:
    mode, pid = check_mode(ctx)
    if mode in ("DFU", "PongoOS"):
        print(f"[+] Device detected in {mode} mode (PID 0x{pid:04x})!")
        break
    elif mode == "Recovery" and not reported_rec:
        print("[!] Device is in Recovery mode (0x1281). Please enter DFU mode.")
        reported_rec = True
    time.sleep(0.5)

if mode == "DFU":
    lib.libusb_exit(ctx)
    time.sleep(2.0)
    print("[*] Launching palera1n to exploit checkm8 and boot PongoOS...")
    while True:
        subprocess.run(["./bin/palera1n", "-p", "-vvv"])
        ctx2 = ctypes.c_void_p()
        lib.libusb_init(ctypes.byref(ctx2))
        pongo_found = False
        for _ in range(12):
            h = lib.libusb_open_device_with_vid_pid(ctx2, 0x05ac, 0x4141)
            if h:
                lib.libusb_close(h)
                pongo_found = True
                break
            time.sleep(0.5)
        lib.libusb_exit(ctx2)
        if pongo_found:
            print("[+] PongoOS detected successfully after checkm8!")
            break
        print("[!] PongoOS not yet detected, retrying palera1n in 2s...")
        time.sleep(2.0)

    ctx = ctypes.c_void_p()
    lib.libusb_init(ctypes.byref(ctx))

time.sleep(1.0)
dev = lib.libusb_open_device_with_vid_pid(ctx, 0x05AC, 0x4141)
assert dev, "Failed to connect to PongoOS device"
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
    lib.libusb_control_transfer(dev, 0x21, 4, 0xFFFF, 0, None, 0, 1000)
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
        lib.libusb_clear_halt(dev, 0x00)
        lib.libusb_control_transfer(dev, 0x21, 4, 0xFFFF, 0, None, 0, 1000)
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

# 1. Upload and modload hakios_helper.bin
mod_data = open("hakios_helper.bin", "rb").read()
upload_data(mod_data, "hakios_helper.bin")
res_mod = cmd("modload")
print(f"[+] modload response:\n{res_mod}")

# 2. Upload flashboot.apfs RAM disk and load to PA 0x804000000 via rdload
rd_data = open("ios27/flashboot.apfs", "rb").read()
upload_data(rd_data, "flashboot.apfs")
res_rd = cmd("rdload")
print(f"[+] rdload response:\n{res_rd}")

# 3. Upload HakiOS ARM64 kernel
kernel_path = "xnu-12377-hakios/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837"
kdata = open(kernel_path, "rb").read()
upload_data(kdata, "mach.development.bcm2837")

# 4. Execute kload (installs kernel, relocates DT, injects RAMDisk property into DT, updates topOfKernelData)
print("[*] Executing kload...")
res_kload = cmd("kload", timeout=15.0)
print(f"[+] kload response:\n{res_kload}")

# 5. Set xargs
boot_args = "-v debug=0x14e cpus=6 a11_ecpu_ps=3 a11_pcpu_ps=4 gpu=1 metal=1 metal_all=1 backlight=0 fb_filter=0 no_reboot=1 rd=md0 root_apfs=ublk0 exec_swap=fsck:/hakios/bin/true,seputil:/hakios/bin/seputil,init_data_protection:/hakios/bin/seputil,mount:/hakios/bin/mount,tzinit:/hakios/bin/tzinit amfi_get_out_of_my_way=1 cs_enforcement_disable=1 launchd_unsecure_cache=1"
print(f"[*] Setting boot arguments: {boot_args}")
res_xargs = cmd(f"xargs {boot_args}")
print(f"[+] xargs response:\n{res_xargs}")

# 6. Enable Framebuffer
print("[*] Enabling Framebuffer (xfb)...")
res_xfb = cmd("xfb")
print(f"[+] xfb response:\n{res_xfb}")

# 6. Verify bootargs
print("[*] Final bootargs structure:")
print(cmd("bootargs"))

# 7. Boot!
print("\n[🚀] Booting HakiOS ARM64 XNU Kernel on iPhone X via bootux (root_apfs=ublk0)...")
raw = b"bootux\n"
buf = ctypes.create_string_buffer(raw, len(raw))
lib.libusb_control_transfer(dev, 0x21, 3, 0, 0, buf, len(raw), 5000)

time.sleep(0.1)
sbuf = ctypes.create_string_buffer(4096)
for _ in range(5):
    r = lib.libusb_control_transfer(dev, 0xA1, 1, 0, 0, sbuf, 4096, 500)
    if r > 0:
        print("[pongoOS]", sbuf.raw[:r].decode("utf-8", errors="replace").strip())
    time.sleep(0.05)

print("[+] bootux command transmitted! Closing PongoOS USB handle and starting UBLK server...")
lib.libusb_release_interface(dev, 0)
lib.libusb_close(dev)

# 8. Serve ios27/system27-prune.apfs over USB (0x1209:0x7580)
img_path = "ios27/system27-prune.apfs"
img_size = os.path.getsize(img_path)
nblks = img_size // 512
print(f"[*] Waiting for iPhone X UBLK USB device (0x1209:0x7580) for {img_path} ({nblks} sectors)...")

def claim_ublk(ctx, max_tries=120):
    for _ in range(max_tries):
        cand = lib.libusb_open_device_with_vid_pid(ctx, 0x1209, 0x7580)
        if cand:
            rc = lib.libusb_claim_interface(cand, 0)
            if rc == 0:
                return cand
            lib.libusb_close(cand)
        time.sleep(0.25)
    return None

def recover_ublk(ctx, udev, reason, err_rc, hard_reset=False):
    print(f"\n[!] UBLK {reason} (rc={err_rc}) after {reqs} reqs ({total_bytes / 1024 / 1024:.2f} MB) - recovering...")
    if udev and not hard_reset and err_rc in (-9, -1):
        ch_rc = lib.libusb_clear_halt(udev, 0x02)
        if ch_rc == 0:
            time.sleep(0.05)
            return udev
    if udev:
        if hard_reset:
            lib.libusb_reset_device(udev)
        lib.libusb_release_interface(udev, 0)
        lib.libusb_close(udev)
    time.sleep(0.25)
    new_udev = claim_ublk(ctx, max_tries=240)
    if new_udev:
        print("[+] UBLK USB link recovered!")
    return new_udev

udev = claim_ublk(ctx, max_tries=120)

if not udev:
    print("[!] Timed out waiting to claim 0x1209:0x7580.")
    lib.libusb_exit(ctx)
    sys.exit(1)

print("[+] UBLK USB device connected! Serving sectors...")
req_buf = ctypes.create_string_buffer(24)
xfer = ctypes.c_int(0)
reqs = 0
total_bytes = 0
t0 = time.time()
last_log_poll = 0.0
log_buf = ctypes.create_string_buffer(512)
touch_cmd_path = "ios27/touch_cmd.txt"

def send_touch(req, wval, widx):
    lib.libusb_control_transfer(udev, 0x40, req, int(wval) & 0xffff, int(widx) & 0xffff, None, 0, 500)

dt_chunks = []
off = 0
while off < 8192:
    drc = lib.libusb_control_transfer(udev, 0xC0, 0x5C, off, 0, log_buf, 512, 500)
    if drc > 0:
        dt_chunks.append(log_buf.raw[:drc])
        off += drc
    else:
        break
if dt_chunks:
    with open("ios27/dt_probe.txt", "wb") as dtf:
        dtf.write(b"".join(dt_chunks))
    print(f"[+] Saved ios27/dt_probe.txt ({off} bytes)")

err_streak = 0
with open(img_path, "rb") as f, open("ios27/ublk_console.log", "wb") as logf:
    while True:
        now = time.time()
        if now - last_log_poll >= 0.25:
            last_log_poll = now
            for _ in range(16):
                lrc = lib.libusb_control_transfer(udev, 0xC0, 0x57, 0, 0, log_buf, 512, 1000)
                if lrc > 0:
                    chunk = log_buf.raw[:lrc]
                    logf.write(chunk)
                    logf.flush()
                    if lrc < 512:
                        break
                else:
                    break
            if os.path.exists(touch_cmd_path):
                try:
                    with open(touch_cmd_path, "r") as tf:
                        cmds = [ln.strip() for ln in tf if ln.strip()]
                    os.remove(touch_cmd_path)
                    for ln in cmds:
                        parts = ln.split()
                        if parts[0] == "tap" and len(parts) >= 3:
                            x, y = int(parts[1]), int(parts[2])
                            send_touch(0x58, x, y)
                            time.sleep(0.05)
                            send_touch(0x5A, x, y)
                        elif parts[0] == "swipe" and len(parts) >= 5:
                            x1, y1, x2, y2 = int(parts[1]), int(parts[2]), int(parts[3]), int(parts[4])
                            ms = int(parts[5]) if len(parts) >= 6 else 250
                            steps = max(5, ms // 20)
                            send_touch(0x58, x1, y1)
                            for s in range(1, steps):
                                time.sleep(ms / 1000.0 / steps)
                                xi = x1 + (x2 - x1) * s // steps
                                yi = y1 + (y2 - y1) * s // steps
                                send_touch(0x59, xi, yi)
                            time.sleep(ms / 1000.0 / steps)
                            send_touch(0x5A, x2, y2)
                        elif parts[0] == "btn" and len(parts) >= 3:
                            send_touch(0x5B, int(parts[1]), int(parts[2]))
                        elif parts[0] in ("lock", "volup", "voldown", "home"):
                            bmap = {"lock": 1, "volup": 2, "voldown": 3, "home": 4}
                            bid = bmap[parts[0]]
                            send_touch(0x5B, bid, 1)
                            time.sleep(0.08)
                            send_touch(0x5B, bid, 0)
                except Exception as e:
                    print(f"\n[!] touch_cmd error: {e}")
        rc = lib.libusb_control_transfer(udev, 0xC0, 0x56, 0, 0, req_buf, 24, 2000)
        if rc == -7:
            err_streak = 0
            continue
        if rc < 0:
            err_streak += 1
            udev = recover_ublk(ctx, udev, "EP0 poll error", rc, hard_reset=(err_streak >= 3 or rc == -4))
            if not udev:
                print(f"\n[*] UBLK link lost permanently after {reqs} reqs ({total_bytes / 1024 / 1024:.2f} MB)")
                break
            continue
        err_streak = 0
        if rc != 24:
            continue
        magic, op, lba, nbytes, _ = struct.unpack("<IIQII", req_buf.raw[:24])
        if magic != 0x55424C4B:
            time.sleep(0.001)
            continue
        if op == 1:  # INFO
            resp = struct.pack("<IIQ", 0x55424C4B, 512, nblks)
            rbuf = ctypes.create_string_buffer(resp, len(resp))
            rc = lib.libusb_bulk_transfer(udev, 0x02, rbuf, len(resp), ctypes.byref(xfer), 5000)
            print(f"[+] Sent UBLK INFO ({nblks} sectors, rc={rc})")
        elif op == 2:  # READ
            f.seek(lba * 512)
            data = f.read(nbytes)
            if len(data) < nbytes:
                data += b"\x00" * (nbytes - len(data))
            dbuf = ctypes.create_string_buffer(data, nbytes)
            rc = lib.libusb_bulk_transfer(udev, 0x02, dbuf, nbytes, ctypes.byref(xfer), 5000)
            if rc != 0:
                udev = recover_ublk(ctx, udev, f"bulk READ error at lba={lba} nbytes={nbytes}", rc, hard_reset=True)
                if not udev:
                    print(f"\n[!] UBLK READ recovery failed at lba={lba} nbytes={nbytes}: rc={rc}")
                    break
                continue
            reqs += 1
            total_bytes += nbytes
            if reqs % 200 == 0 or reqs <= 5:
                dt = max(time.time() - t0, 0.001)
                sys.stdout.write(f"\r  [UBLK] {reqs} reqs, {total_bytes / 1024 / 1024:.1f} MB ({total_bytes / dt / 1024 / 1024:.2f} MB/s), last lba={lba}")
                sys.stdout.flush()

if udev:
    lib.libusb_release_interface(udev, 0)
    lib.libusb_close(udev)
lib.libusb_exit(ctx)
sys.exit(0)
