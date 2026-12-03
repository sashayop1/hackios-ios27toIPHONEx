#include <stdint.h>
#include <stddef.h>
#include "iso_font_printable.h"

struct pongo_boot_video {
    uint64_t v_baseAddr;
    uint64_t v_display;
    uint64_t v_rowBytes;
    uint64_t v_width;
    uint64_t v_height;
    uint64_t v_depth;
};

struct pongo_boot_args {
    uint16_t Revision;
    uint16_t Version;
    uint32_t _pad;
    uint64_t virtBase;
    uint64_t physBase;
    uint64_t memSize;
    uint64_t topOfKernelData;
    struct pongo_boot_video Video;
    uint32_t machineType;
    uint32_t _pad2;
    void *deviceTreeP;
    uint32_t deviceTreeLength;
    char CommandLine[608];
    uint32_t _pad3;
    uint64_t bootFlags;
    uint64_t memSizeActual;
};

extern struct pongo_boot_args *gBootArgs;
extern void *gEntryPoint;
extern void *loader_xfer_recv_data;
extern uint32_t loader_xfer_recv_count;
extern void *phystokv(uint64_t pa);
extern void cache_clean_and_invalidate(void *address, size_t size);
extern void invalidate_icache(void);
extern int printf(const char *fmt, ...);
extern void command_register(const char *name, const char *desc, void (*cb)(const char *cmd, char *args));

struct pongo_exports {
    const char *name;
    void *value;
};

char *module_name = "hakios_helper";
struct pongo_exports exported_symbols[1];

struct macho_header_64 {
    uint32_t magic;
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
};

struct macho_load_command {
    uint32_t cmd;
    uint32_t cmdsize;
};

struct macho_segment_command_64 {
    uint32_t cmd;
    uint32_t cmdsize;
    char segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    uint32_t maxprot;
    uint32_t initprot;
    uint32_t nsects;
    uint32_t flags;
};

static void fast_copy(void *dst, const void *src, size_t n) {
    uint8_t *d8 = (uint8_t *)dst;
    const uint8_t *s8 = (const uint8_t *)src;
    if ((((uintptr_t)d8 | (uintptr_t)s8) & 7U) == 0) {
        uint64_t *d64 = (uint64_t *)d8;
        const uint64_t *s64 = (const uint64_t *)s8;
        while (n >= 8) {
            *d64++ = *s64++;
            n -= 8;
        }
        d8 = (uint8_t *)d64;
        s8 = (const uint8_t *)s64;
    }
    while (n--) {
        *d8++ = *s8++;
    }
}

static void fast_zero(void *dst, size_t n) {
    uint8_t *d8 = (uint8_t *)dst;
    while (n && (((uintptr_t)d8) & 7U)) {
        *d8++ = 0;
        n--;
    }
    uint64_t *d64 = (uint64_t *)d8;
    while (n >= 8) {
        *d64++ = 0;
        n -= 8;
    }
    d8 = (uint8_t *)d64;
    while (n--) {
        *d8++ = 0;
    }
}

static void fast_set(void *dst, uint8_t val, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) {
        *d++ = val;
    }
}

static int fast_cmp(const void *s1, const void *s2, size_t n) {
    const uint8_t *p1 = (const uint8_t *)s1;
    const uint8_t *p2 = (const uint8_t *)s2;
    while (n--) {
        if (*p1 != *p2) return *p1 - *p2;
        p1++; p2++;
    }
    return 0;
}

// -------------------------------------------------------------
// OLED Diagnostic Exception & Checkpoint Tracer
// -------------------------------------------------------------

static uint64_t g_fb_base = 0x8b15f4000ULL;
static uint32_t g_fb_width = 1125;
static uint32_t g_fb_height = 2436;
static uint32_t g_fb_row_pixels = 1136;
static uint64_t g_target_checkpoint = 0;

static uint64_t va_to_pa(uint64_t va) {
    uint64_t par = 0;
    __asm__ volatile(
        "at s1e1r, %1\n"
        "isb\n"
        "mrs %0, par_el1\n"
        : "=r"(par)
        : "r"(va)
        : "memory"
    );
    if (par & 1) {
        return 0;
    }
    return (par & 0x0000fffffffff000ULL) | (va & 0xfffULL);
}

static void hex64(char *buf, uint64_t val) {
    static const char hex[] = "0123456789abcdef";
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++) {
        buf[2 + i] = hex[(val >> ((15 - i) * 4)) & 0xf];
    }
    buf[18] = '\0';
}

static void draw_char(volatile uint32_t *fb, uint32_t x, uint32_t y, char c, uint32_t fg, uint32_t bg, uint32_t scale) {
    if (c < 32 || c > 126) c = '?';
    const unsigned char *glyph = &iso_font_printable[(c - 32) * 16];
    for (uint32_t r = 0; r < 16; r++) {
        unsigned char row = glyph[r];
        for (uint32_t c_bit = 0; c_bit < 8; c_bit++) {
            uint32_t color = (row & (1 << c_bit)) ? fg : bg;
            for (uint32_t sy = 0; sy < scale; sy++) {
                for (uint32_t sx = 0; sx < scale; sx++) {
                    uint32_t px = x + c_bit * scale + sx;
                    uint32_t py = y + r * scale + sy;
                    if (px < g_fb_width && py < g_fb_height) {
                        fb[py * g_fb_row_pixels + px] = color;
                    }
                }
            }
        }
    }
}

static void draw_string(volatile uint32_t *fb, uint32_t x, uint32_t y, const char *s, uint32_t fg, uint32_t bg, uint32_t scale) {
    uint32_t cur_x = x;
    uint32_t cur_y = y;
    while (*s) {
        if (*s == '\n') {
            cur_x = x;
            cur_y += 18 * scale;
        } else {
            draw_char(fb, cur_x, cur_y, *s, fg, bg, scale);
            cur_x += 8 * scale;
        }
        s++;
    }
}

static void draw_log_slice(volatile uint32_t *fb, uint32_t margin_x, uint32_t *yp,
                           uint32_t max_y, uint32_t max_lines,
                           const volatile char *log, uint32_t start, uint32_t end,
                           uint32_t fg, uint32_t bg, uint32_t scale, int stop_on_section) {
    char chunk[72];
    uint32_t ci = 0;
    uint32_t lines = 0;
    uint32_t i = start;

    if (stop_on_section) {
        while (i < end && (log[i] == '\n' || log[i] == '\r')) {
            i++;
        }
    }
    for (; i < end && lines < max_lines && *yp < max_y; i++) {
        char c = log[i];
        if (stop_on_section && i + 3 < end &&
            log[i] == '-' && log[i + 1] == '-' && log[i + 2] == '-' && log[i + 3] == ' ') {
            break;
        }
        if (c == '\n' || ci == 64) {
            if (ci > 0 || !stop_on_section) {
                chunk[ci] = '\0';
                draw_string(fb, margin_x, *yp, chunk, fg, bg, scale);
                *yp += 34;
                lines++;
            }
            ci = 0;
            if (c == '\n') continue;
        }
        if (c >= 32 && c <= 126) {
            chunk[ci++] = c;
        }
    }
    if (ci > 0 && lines < max_lines && *yp < max_y) {
        chunk[ci] = '\0';
        draw_string(fb, margin_x, *yp, chunk, fg, bg, scale);
        *yp += 34;
    }
}

static int line_has_kw(const char *s, uint32_t len, const char *kw) {
    uint32_t klen = 0;
    while (kw[klen]) klen++;
    if (klen == 0 || len < klen) return 0;
    for (uint32_t i = 0; i <= len - klen; i++) {
        if (fast_cmp(s + i, kw, klen) == 0) return 1;
    }
    return 0;
}

static void draw_matching_lines(volatile uint32_t *fb, uint32_t margin_x, uint32_t *yp,
                                uint32_t max_y, uint32_t max_lines,
                                const volatile char *log, uint32_t start, uint32_t end,
                                uint32_t fg, uint32_t bg, uint32_t scale) {
    char line[72];
    uint32_t li = 0;
    uint32_t shown = 0;

    for (uint32_t i = start; i <= end && shown < max_lines && *yp < max_y; i++) {
        char c = (i < end) ? log[i] : '\n';
        if (c == '\n') {
            if (li > 0) {
                line[li] = '\0';
                if (line_has_kw(line, li, "=== ") ||
                    line_has_kw(line, li, "[FAIL]") ||
                    line_has_kw(line, li, "init:") ||
                    line_has_kw(line, li, "stage0:") ||
                    line_has_kw(line, li, "switch_root")) {
                    draw_string(fb, margin_x, *yp, line, fg, bg, scale);
                    *yp += 34;
                    shown++;
                }
            }
            li = 0;
            continue;
        }
        if (c >= 32 && c <= 126 && li < 64) {
            line[li++] = c;
        }
    }
}

extern void tracer_entry(void);
__asm__(
    ".text\n"
    ".align 4\n"
    ".global _tracer_entry\n"
    "_tracer_entry:\n"
    "    msr daifset, #0xf\n"
    "    mrs x9, sctlr_el1\n"
    "    bic x9, x9, #1\n"
    "    bic x9, x9, #4\n"
    "    msr sctlr_el1, x9\n"
    "    isb\n"
    "    mov x9, #(3 << 20)\n"
    "    msr cpacr_el1, x9\n"
    "    isb\n"
    "    cmp x2, #2\n"
    "    b.eq 2f\n"
    "    mrs x4, elr_el1\n"
    "    mrs x5, far_el1\n"
    "    mov x6, lr\n"
    "    mov x7, sp\n"
    "2:\n"
    "    adrp x9, _tracer_stack_top@PAGE\n"
    "    add x9, x9, _tracer_stack_top@PAGEOFF\n"
    "    mov sp, x9\n"
    "    bl _tracer_c_handler\n"
    "3:  wfe\n"
    "    b 3b\n"
    ".data\n"
    ".align 4\n"
    "_tracer_stack:\n"
    "    .space 16384\n"
    "_tracer_stack_top:\n"
);

void tracer_c_handler(uint64_t arg0, uint64_t arg1, uint64_t reason, uint64_t code,
                      uint64_t fault_pc, uint64_t fault_addr, uint64_t lr, uint64_t sp) {
    if (!g_fb_base) g_fb_base = 0x8b15f4000ULL;
    if (!g_fb_width) g_fb_width = 1125;
    if (!g_fb_height) g_fb_height = 2436;
    if (!g_fb_row_pixels) g_fb_row_pixels = 1136;
    volatile uint32_t *fb = (volatile uint32_t *)g_fb_base;

    // 30-bit X2R10G10B10 colors: Dark Red (Exception), Blue (Checkpoint), Purple (Panic)
    uint32_t bg = (reason == 1) ? 0x18000000 : ((reason == 2) ? 0x00000280 : 0x18000200);
    uint32_t fg = 0x3FFFFFFF;
    uint32_t yellow = 0x3FFFFC00;

    // Clear full screen
    for (uint32_t cy = 0; cy < g_fb_height; cy++) {
        for (uint32_t cx = 0; cx < g_fb_width; cx++) {
            fb[cy * g_fb_row_pixels + cx] = bg;
        }
    }

    int scale = 2; // 16x32 font size
    uint32_t margin_x = 40;
    uint32_t y = 80;

    draw_string(fb, margin_x, y, "========================================", fg, bg, scale);
    y += 36;

    if (reason == 1) {
        draw_string(fb, margin_x, y, " [!] HAKIOS EARLY EXCEPTION CAUGHT", yellow, bg, scale);
    } else if (reason == 2) {
        draw_string(fb, margin_x, y, " [*] HAKIOS BOOT TRACER", yellow, bg, scale);
    } else {
        draw_string(fb, margin_x, y, " [x] HAKIOS KERNEL PANIC / HALT", yellow, bg, scale);
    }
    y += 36;
    draw_string(fb, margin_x, y, "========================================", fg, bg, scale);
    y += 44;

    _Alignas(16) char buf[64];
    if (reason == 2) {
        hex64(buf, code);
        draw_string(fb, margin_x, y, "CHECKPOINT:", yellow, bg, scale);
        draw_string(fb, margin_x + 200, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, fault_pc);
        draw_string(fb, margin_x, y, "SCTLR_EL1: ", yellow, bg, scale);
        draw_string(fb, margin_x + 200, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, fault_addr);
        draw_string(fb, margin_x, y, "MMFR0_EL1: ", yellow, bg, scale);
        draw_string(fb, margin_x + 200, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, lr);
        draw_string(fb, margin_x, y, "VBAR_EL1:  ", yellow, bg, scale);
        draw_string(fb, margin_x + 200, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, sp);
        draw_string(fb, margin_x, y, "CurrentEL: ", yellow, bg, scale);
        draw_string(fb, margin_x + 200, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, arg0);
        draw_string(fb, margin_x, y, "TCR_EL1:   ", yellow, bg, scale);
        draw_string(fb, margin_x + 200, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, arg1);
        draw_string(fb, margin_x, y, "TTBR1_EL1: ", yellow, bg, scale);
        draw_string(fb, margin_x + 200, y, buf, fg, bg, scale);
        y += 36;
    } else {
        hex64(buf, reason);
        draw_string(fb, margin_x, y, "REASON:  ", yellow, bg, scale);
        draw_string(fb, margin_x + 160, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, code);
        draw_string(fb, margin_x, y, "ESR_EL1: ", yellow, bg, scale);
        draw_string(fb, margin_x + 160, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, fault_pc);
        draw_string(fb, margin_x, y, "ELR_EL1: ", yellow, bg, scale);
        draw_string(fb, margin_x + 160, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, fault_addr);
        draw_string(fb, margin_x, y, "FAR_EL1: ", yellow, bg, scale);
        draw_string(fb, margin_x + 160, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, lr);
        draw_string(fb, margin_x, y, "LR:      ", yellow, bg, scale);
        draw_string(fb, margin_x + 160, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, sp);
        draw_string(fb, margin_x, y, "SP:      ", yellow, bg, scale);
        draw_string(fb, margin_x + 160, y, buf, fg, bg, scale);
        y += 36;
    }

    draw_string(fb, margin_x, y, "========================================", fg, bg, scale);
    y += 40;

    // If panic log present (reason == 0)
    if (reason == 0) {
        hex64(buf, arg0);
        draw_string(fb, margin_x, y, "LOG PA: ", yellow, bg, scale);
        draw_string(fb, margin_x + 160, y, buf, fg, bg, scale);
        y += 36;

        hex64(buf, arg1);
        draw_string(fb, margin_x, y, "LOG LEN:", yellow, bg, scale);
        draw_string(fb, margin_x + 160, y, buf, fg, bg, scale);
        y += 36;

        if (arg0 && arg1) {
            uint64_t w0 = *(volatile uint64_t *)arg0;
            hex64(buf, w0);
            draw_string(fb, margin_x, y, "HEX0:   ", yellow, bg, scale);
            draw_string(fb, margin_x + 160, y, buf, fg, bg, scale);
            y += 40;

            uint32_t total = (uint32_t)arg1;
            const volatile char *log = (const volatile char *)arg0;
            uint32_t max_show = 750;
            uint32_t start = (total > max_show) ? (total - max_show) : 0;

            /* Find "== PANIC" anywhere in the log so late panics are shown in PANIC HEAD. */
            uint32_t panic_off = 0;
            uint8_t has_panic = 0;
            for (uint32_t pi = 0; pi + 8 <= total; pi++) {
                if (log[pi] == '=' && log[pi + 1] == '=' && log[pi + 2] == ' ' &&
                    log[pi + 3] == 'P' && log[pi + 4] == 'A' && log[pi + 5] == 'N' &&
                    log[pi + 6] == 'I' && log[pi + 7] == 'C') {
                    panic_off = pi;
                    has_panic = 1;
                    break;
                }
            }

            if (start > 0 || has_panic) {
                draw_string(fb, margin_x, y, "PANIC HEAD:", yellow, bg, scale);
                y += 38;
                uint32_t head_start = has_panic ? (panic_off > 200 ? panic_off - 200 : 0) : 0;
                uint32_t head_end = head_start + (has_panic ? 850 : 512);
                if (head_end > total) head_end = total;
                draw_log_slice(fb, margin_x, &y, g_fb_height - 520, has_panic ? 11 : 7,
                               log, head_start, head_end, fg, bg, scale, has_panic ? 0 : 1);
                y += 8;

                if (!has_panic && w0 != 0x494e4150203d3d0aULL) {
                    draw_string(fb, margin_x, y, "INIT SUMMARY:", yellow, bg, scale);
                    y += 38;
                    draw_matching_lines(fb, margin_x, &y, g_fb_height - 320, 14,
                                        log, 0, start, fg, bg, scale);
                    y += 8;
                }
            }

            draw_string(fb, margin_x, y, start ? "PANIC LOG (TAIL):" : "PANIC LOG:", yellow, bg, scale);
            y += 38;
            draw_log_slice(fb, margin_x, &y, g_fb_height - 40, 30,
                           log, start, total, fg, bg, scale, 0);
        }
    }

    while (1) {
        __asm__ volatile("wfe");
    }
}

// -------------------------------------------------------------
// PongoOS Commands: rdload, kload, kcheck
// -------------------------------------------------------------

static uint64_t g_ramdisk_pa = 0x805000000ULL;
static uint64_t g_ramdisk_size = 0;

static void cmd_rdload(const char *cmd, char *args) {
    (void)cmd;
    (void)args;
    if (!loader_xfer_recv_count || !loader_xfer_recv_data) {
        printf("[HakiOS] Error: No uploaded ramdisk in memory!\n");
        return;
    }
    g_ramdisk_size = loader_xfer_recv_count;
    void *dst = phystokv(g_ramdisk_pa);
    printf("[HakiOS] Copying %u bytes of RAMDisk to PA 0x%llx (VA %p)...\n",
           loader_xfer_recv_count, g_ramdisk_pa, dst);
    fast_copy(dst, loader_xfer_recv_data, loader_xfer_recv_count);
    cache_clean_and_invalidate(dst, (g_ramdisk_size + 0x3fff) & ~0x3fffULL);
    loader_xfer_recv_count = 0;
    printf("[HakiOS] RAMDisk copied successfully! PA=0x%llx, size=%llu\n",
           g_ramdisk_pa, g_ramdisk_size);
}

static void cmd_kcheck(const char *cmd, char *args) {
    (void)cmd;
    if (args && *args) {
        uint64_t cp = 0;
        const char *p = args;
        while (*p == ' ') p++;
        while (*p >= '0' && *p <= '9') {
            cp = cp * 10 + (uint64_t)(*p - '0');
            p++;
        }
        g_target_checkpoint = cp;
        printf("[HakiOS] Target checkpoint set to: %llu\n", g_target_checkpoint);
    } else {
        printf("[HakiOS] Current target checkpoint: %llu\n", g_target_checkpoint);
    }
}

static uint32_t dt_rd32(const uint8_t *p) {
    uint32_t v = 0;
    fast_copy(&v, p, sizeof(v));
    return v;
}

static void dt_wr32(uint8_t *p, uint32_t v) {
    fast_copy(p, &v, sizeof(v));
}

static uint64_t dt_rd64(const uint8_t *p) {
    uint64_t v = 0;
    fast_copy(&v, p, sizeof(v));
    return v;
}

static uint32_t cstr_nlen(const char *s, uint32_t maxlen) {
    uint32_t n = 0;
    while (n < maxlen && s[n]) n++;
    return n;
}

static int cstr_has(const char *hay, const char *needle) {
    return line_has_kw(hay, cstr_nlen(hay, 256), needle);
}

struct dt_scan_ctx {
    uint32_t dt_len;
    uint32_t chosen_hdr_off;
    uint32_t chosen_props_end;
    int      chosen_has_board;
};

static uint32_t dt_scan_node(uint8_t *dt, uint32_t off, const char *parent_path,
                             struct dt_scan_ctx *ctx) {
    if (off + 8 > ctx->dt_len) return ctx->dt_len;
    uint32_t nprops = dt_rd32(dt + off);
    uint32_t nchildren = dt_rd32(dt + off + 4);
    uint32_t pos = off + 8;

    const uint8_t *name_p = NULL, *compat_p = NULL, *reg_p = NULL, *irq_p = NULL;
    uint32_t name_len = 0, compat_len = 0, reg_len = 0, irq_len = 0;
    int has_board = 0;

    for (uint32_t p = 0; p < nprops && pos + 36 <= ctx->dt_len; p++) {
        const char *pname = (const char *)(dt + pos);
        uint32_t plen = dt_rd32(dt + pos + 32) & 0x7fffffffU;
        uint32_t padded = (plen + 3U) & ~3U;
        const uint8_t *pval = dt + pos + 36;
        if (pos + 36 + padded > ctx->dt_len) return ctx->dt_len;

        if (fast_cmp(pname, "name\0", 5) == 0) {
            name_p = pval;
            name_len = plen;
        } else if (fast_cmp(pname, "compatible\0", 11) == 0) {
            compat_p = pval;
            compat_len = plen;
        } else if (fast_cmp(pname, "reg\0", 4) == 0) {
            reg_p = pval;
            reg_len = plen;
        } else if (fast_cmp(pname, "interrupts\0", 11) == 0) {
            irq_p = pval;
            irq_len = plen;
        } else if (fast_cmp(pname, "darwin-board\0", 13) == 0) {
            has_board = 1;
        }
        pos += 36 + padded;
    }

    char path[128];
    uint32_t plen_str = cstr_nlen(parent_path, 96);
    fast_copy(path, parent_path, plen_str);
    if (!name_p || name_len == 0 ||
        (parent_path[0] == '\0' && name_len >= 11 && fast_cmp(name_p, "device-tree", 11) == 0)) {
        path[plen_str] = '\0';
    } else {
        uint32_t nlen = cstr_nlen((const char *)name_p, name_len);
        if (plen_str + 1 + nlen < sizeof(path)) {
            path[plen_str] = '/';
            fast_copy(path + plen_str + 1, name_p, nlen);
            path[plen_str + 1 + nlen] = '\0';
        } else {
            path[plen_str] = '\0';
        }
    }

    if (fast_cmp(path, "/chosen", 8) == 0) {
        ctx->chosen_hdr_off = off;
        ctx->chosen_props_end = pos;
        ctx->chosen_has_board = has_board;
    }

    if (cstr_has(path, "/arm-io/") &&
        (cstr_has(path, "usb") || cstr_has(path, "otg") || cstr_has(path, "dart") ||
         cstr_has(path, "ans") || cstr_has(path, "nvme") || cstr_has(path, "disp") ||
         cstr_has(path, "pmu") || cstr_has(path, "backlight") || cstr_has(path, "button") ||
         cstr_has(path, "pcie") || cstr_has(path, "aic"))) {
        char cbuf[64];
        uint32_t cl = compat_len < 63 ? compat_len : 63;
        for (uint32_t k = 0; k < cl; k++) {
            char ch = (char)compat_p[k];
            cbuf[k] = (ch == '\0') ? ((k + 1 < cl) ? ',' : '\0') : ch;
        }
        cbuf[cl] = '\0';
        printf("[DT] %s compat=[%s]", path, cbuf);
        if (reg_p && reg_len >= 8) {
            printf(" reg=[");
            uint32_t cnt = reg_len / 8;
            if (cnt > 4) cnt = 4;
            for (uint32_t k = 0; k < cnt; k++) {
                printf("%s0x%llx", k ? "," : "", dt_rd64(reg_p + k * 8));
            }
            printf("]");
        }
        if (irq_p && irq_len >= 4) {
            printf(" irq=[");
            uint32_t cnt = irq_len / 4;
            if (cnt > 6) cnt = 6;
            for (uint32_t k = 0; k < cnt; k++) {
                printf("%s%u", k ? "," : "", dt_rd32(irq_p + k * 4));
            }
            printf("]");
        }
        printf("\n");
    }

    for (uint32_t c = 0; c < nchildren && pos < ctx->dt_len; c++) {
        pos = dt_scan_node(dt, pos, path, ctx);
    }
    return pos;
}

static void cmd_kload(const char *cmd, char *args) {
    (void)cmd;
    (void)args;
    if (!loader_xfer_recv_count || !loader_xfer_recv_data ||
        loader_xfer_recv_count < sizeof(struct macho_header_64)) {
        printf("[HakiOS] Error: No uploaded kernel in memory!\n");
        return;
    }

    const uint8_t *kfile = (const uint8_t *)loader_xfer_recv_data;
    const struct macho_header_64 *mh = (const struct macho_header_64 *)kfile;
    if (mh->magic != 0xfeedfacfU) {
        printf("[HakiOS] Error: Bad Mach-O magic 0x%x!\n", mh->magic);
        return;
    }
    if (sizeof(*mh) + mh->sizeofcmds > loader_xfer_recv_count) {
        printf("[HakiOS] Error: Mach-O load commands exceed file size!\n");
        return;
    }

    uint64_t phys_base = 0x802000000ULL;           // 32 MB aligned
    uint64_t new_virt  = 0xfffffff006000000ULL;    // 32 MB aligned
    uint64_t slide     = phys_base - new_virt;     // pa = va + slide

    // Pass 1: discover VM extent and entry point from Mach-O load commands
    uint64_t vm_lo = ~0ULL;
    uint64_t vm_hi = 0ULL;
    uint64_t entry_pc = 0ULL;
    const uint8_t *cmd_ptr = kfile + sizeof(*mh);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct macho_load_command *lc = (const struct macho_load_command *)cmd_ptr;
        if (lc->cmdsize < sizeof(*lc) || (cmd_ptr - kfile) + lc->cmdsize > loader_xfer_recv_count) {
            printf("[HakiOS] Error: Invalid Mach-O load command %u\n", i);
            return;
        }
        if (lc->cmd == 0x19U) { // LC_SEGMENT_64
            const struct macho_segment_command_64 *sg = (const struct macho_segment_command_64 *)cmd_ptr;
            if (sg->vmsize > 0) {
                if (sg->fileoff + sg->filesize > loader_xfer_recv_count || sg->filesize > sg->vmsize) {
                    printf("[HakiOS] Error: Segment %s out of bounds\n", sg->segname);
                    return;
                }
                if (sg->vmaddr < vm_lo) vm_lo = sg->vmaddr;
                if (sg->vmaddr + sg->vmsize > vm_hi) vm_hi = sg->vmaddr + sg->vmsize;
            }
        } else if (lc->cmd == 0x5U) { // LC_UNIXTHREAD
            if (lc->cmdsize >= 16 + 33 * 8) {
                entry_pc = *(const uint64_t *)(cmd_ptr + 16 + 32 * 8);
            }
        }
        cmd_ptr += lc->cmdsize;
    }

    if (vm_lo == ~0ULL || vm_hi <= vm_lo || entry_pc == 0ULL) {
        printf("[HakiOS] Error: Missing segments or LC_UNIXTHREAD in kernel!\n");
        return;
    }
    if (vm_lo < new_virt) {
        printf("[HakiOS] Error: vm_lo 0x%llx < new_virt 0x%llx!\n", vm_lo, new_virt);
        return;
    }

    uint64_t kern_lo = vm_lo + slide;
    uint64_t kern_hi = (vm_hi + slide + 0x3fffULL) & ~0x3fffULL;
    if (((kern_lo ^ vm_lo) & 0x1ffffffULL) != 0ULL) {
        printf("[HakiOS] Error: 32MB L2 block offset mismatch (kern_lo=0x%llx, vm_lo=0x%llx)!\n",
               kern_lo, vm_lo);
        return;
    }

    uint64_t ba_pa = (uint64_t)gBootArgs;
    struct pongo_boot_args *ba = (ba_pa >= 0x800000000ULL)
                                     ? (struct pongo_boot_args *)phystokv(ba_pa)
                                     : gBootArgs;

    uint64_t dt_aligned = (ba->deviceTreeLength + 64ULL + 0x3fffULL) & ~0x3fffULL;
    uint64_t new_dt_pa = kern_hi;
    if (g_ramdisk_size > 0 && new_dt_pa + dt_aligned > g_ramdisk_pa) {
        printf("[HakiOS] Error: Kernel+DT (0x%llx) overlaps RAMDisk (0x%llx)!\n",
               new_dt_pa + dt_aligned, g_ramdisk_pa);
        return;
    }

    uint64_t kfile_pa = va_to_pa((uint64_t)kfile);
    printf("[HakiOS] gBootArgs PA=0x%llx, xfer VA=%p PA=0x%llx (%u bytes)\n",
           ba_pa, kfile, kfile_pa, loader_xfer_recv_count);
    printf("[HakiOS] Current virtBase=0x%llx, physBase=0x%llx, dtP=%p\n",
           ba->virtBase, ba->physBase, ba->deviceTreeP);
    printf("[HakiOS] Kernel VA 0x%llx..0x%llx -> PA 0x%llx..0x%llx (slide=0x%llx)\n",
           vm_lo, vm_hi, kern_lo, kern_hi, slide);

    // Populate framebuffer parameters for tracer
    g_fb_base = ba->Video.v_baseAddr ? ba->Video.v_baseAddr : 0x8b15f4000ULL;
    g_fb_width = ba->Video.v_width ? (uint32_t)ba->Video.v_width : 1125;
    g_fb_height = ba->Video.v_height ? (uint32_t)ba->Video.v_height : 2436;
    g_fb_row_pixels = ba->Video.v_rowBytes ? (uint32_t)(ba->Video.v_rowBytes / 4) : 1136;
    printf("[HakiOS] Framebuffer: base=0x%llx, %ux%u (row_pixels=%u, v_depth=0x%llx, v_display=0x%llx)\n",
           g_fb_base, g_fb_width, g_fb_height, g_fb_row_pixels,
           (unsigned long long)ba->Video.v_depth, (unsigned long long)ba->Video.v_display);

    // Calculate DeviceTree physical address
    uint64_t dt_pa = 0;
    if ((uint64_t)ba->deviceTreeP >= ba->virtBase) {
        dt_pa = (uint64_t)ba->deviceTreeP - ba->virtBase + ba->physBase;
    } else {
        dt_pa = (uint64_t)ba->deviceTreeP;
    }
    printf("[HakiOS] Calculated DeviceTree PA: 0x%llx\n", dt_pa);

    // Pass 2: map each LC_SEGMENT_64 (zero-fill BSS, then copy file contents)
    cmd_ptr = kfile + sizeof(*mh);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct macho_load_command *lc = (const struct macho_load_command *)cmd_ptr;
        if (lc->cmd == 0x19U) {
            const struct macho_segment_command_64 *sg = (const struct macho_segment_command_64 *)cmd_ptr;
            if (sg->vmsize > 0) {
                uint64_t seg_pa = sg->vmaddr + slide;
                void *seg_va = phystokv(seg_pa);
                fast_zero(seg_va, (size_t)sg->vmsize);
                if (sg->filesize > 0) {
                    fast_copy(seg_va, kfile + sg->fileoff, (size_t)sg->filesize);
                }
                printf("[HakiOS]   Seg %s: VA 0x%llx PA 0x%llx file 0x%llx mem 0x%llx\n",
                       sg->segname, sg->vmaddr, seg_pa, sg->filesize, sg->vmsize);
            }
        }
        cmd_ptr += lc->cmdsize;
    }
    loader_xfer_recv_count = 0;

    // Relocate DeviceTree immediately after expanded kernel image (kern_hi)
    void *new_dt_dst = phystokv(new_dt_pa);
    void *dt_src = (dt_pa >= 0x800000000ULL) ? phystokv(dt_pa) : (void *)dt_pa;
    printf("[HakiOS] Relocating DeviceTree (%u bytes) from PA 0x%llx to PA 0x%llx (VA %p)...\n",
           ba->deviceTreeLength, dt_pa, new_dt_pa, new_dt_dst);
    fast_copy(new_dt_dst, dt_src, ba->deviceTreeLength);

    // Inject RAMDisk into relocated DeviceTree if ramdisk was loaded
    if (g_ramdisk_size > 0) {
        uint8_t *dt = (uint8_t *)new_dt_dst;
        int found = 0;
        for (uint32_t i = 0; i < ba->deviceTreeLength - 64; i++) {
            if (fast_cmp(&dt[i], "MemoryMapReserved-0\0", 20) == 0) {
                fast_set(&dt[i], 0, 32);
                fast_copy(&dt[i], "RAMDisk", 7);
                uint32_t prop_len = 16;
                uint64_t pair[2] = { g_ramdisk_pa, g_ramdisk_size };
                fast_copy(&dt[i + 32], &prop_len, sizeof(prop_len));
                fast_copy(&dt[i + 36], pair, sizeof(pair));
                printf("[HakiOS] Successfully injected RAMDisk property into DeviceTree!\n");
                printf("[HakiOS]   PA: 0x%llx, Size: %llu bytes (0x%llx)\n",
                       pair[0], pair[1], pair[1]);
                found = 1;
                break;
            }
        }
        if (!found) {
            printf("[HakiOS] WARNING: Could not find MemoryMapReserved-0 in DeviceTree!\n");
        }
    }

    // Probe live A11 DeviceTree nodes and inject /chosen/darwin-board = "apple-d221"
    {
        uint8_t *dt = (uint8_t *)new_dt_dst;
        struct dt_scan_ctx ctx = { ba->deviceTreeLength, 0, 0, 0 };
        dt_scan_node(dt, 0, "", &ctx);
        if (ctx.chosen_hdr_off != 0 && !ctx.chosen_has_board &&
            ba->deviceTreeLength + 48 <= dt_aligned) {
            uint32_t ins = 48;
            for (uint32_t k = ctx.dt_len; k > ctx.chosen_props_end; k--) {
                dt[k + ins - 1] = dt[k - 1];
            }
            fast_zero(dt + ctx.chosen_props_end, ins);
            fast_copy(dt + ctx.chosen_props_end, "darwin-board", 12);
            dt_wr32(dt + ctx.chosen_props_end + 32, 11);
            fast_copy(dt + ctx.chosen_props_end + 36, "apple-d221", 11);
            dt_wr32(dt + ctx.chosen_hdr_off, dt_rd32(dt + ctx.chosen_hdr_off) + 1);
            ba->deviceTreeLength += ins;
            printf("[HakiOS] Injected /chosen/darwin-board = \"apple-d221\"\n");
        }
    }

    // Update boot args in place via virtual pointer ba
    uint64_t old_phys = ba->physBase;
    ba->virtBase = new_virt;
    ba->physBase = phys_base;

    if (phys_base > old_phys && ba->memSize > (phys_base - old_phys)) {
        ba->memSize -= (phys_base - old_phys);
    }

    uint64_t new_dt_va = new_virt + (new_dt_pa - phys_base);
    ba->deviceTreeP = (void *)new_dt_va;

    if (g_ramdisk_size > 0) {
        ba->topOfKernelData = g_ramdisk_pa + ((g_ramdisk_size + 0x3fffULL) & ~0x3fffULL);
    } else {
        ba->topOfKernelData = new_dt_pa + dt_aligned;
    }

    // Calculate physical address of tracer_entry via hardware AT translation
    uint64_t tracer_pa = va_to_pa((uint64_t)&tracer_entry);
    if (!tracer_pa) {
        tracer_pa = (uint64_t)&tracer_entry;
    }
    printf("[HakiOS] tracer_entry VA=%p, PA=0x%llx\n", &tracer_entry, tracer_pa);

    // Dynamically scan mapped kernel image for XNULDRST loader_stub_slot
    uint64_t *k_scan = (uint64_t *)phystokv(kern_lo);
    uint64_t *k_end  = (uint64_t *)phystokv(kern_hi - 32);
    int hooked = 0;
    for (uint64_t *slot = k_scan; slot <= k_end; slot++) {
        if (slot[0] == 0x545352444C554E58ULL /* "XNULDRST" */) {
            slot[1] = tracer_pa;
            slot[2] = g_target_checkpoint;
            slot[3] = slide;
            uint64_t slot_pa = kern_lo + ((uint64_t)slot - (uint64_t)k_scan);
            printf("[HakiOS] Hooked loader_stub_slot at PA 0x%llx!\n", slot_pa);
            printf("[HakiOS]   Return stub PA: 0x%llx, Checkpoint: %llu, Slide: 0x%llx\n",
                   slot[1], slot[2], slot[3]);
            hooked = 1;
            break;
        }
    }
    if (!hooked) {
        printf("[HakiOS] ERROR: XNULDRST loader_stub_slot not found in kernel!\n");
    }

    gEntryPoint = (void *)(entry_pc + slide);

    // Flush caches over mapped kernel segments, DT, boot_args, and helper state
    cache_clean_and_invalidate(phystokv(kern_lo), (size_t)(kern_hi - kern_lo));
    cache_clean_and_invalidate(new_dt_dst, (size_t)dt_aligned);
    cache_clean_and_invalidate(ba, sizeof(*ba));
    cache_clean_and_invalidate(&g_fb_base, 0x1000);
    invalidate_icache();

    printf("[HakiOS] Updated ba: virtBase=0x%llx, physBase=0x%llx, dtP=%p, topOfKD=0x%llx\n",
           ba->virtBase, ba->physBase, ba->deviceTreeP, ba->topOfKernelData);
    printf("[HakiOS] New gEntryPoint: %p (entry_pc=0x%llx)\n", gEntryPoint, entry_pc);
}

void module_entry(void) {
    uint64_t ba_pa = (uint64_t)gBootArgs;
    struct pongo_boot_args *ba = (ba_pa >= 0x800000000ULL)
                                     ? (struct pongo_boot_args *)phystokv(ba_pa)
                                     : gBootArgs;
    printf("[HakiOS] Helper module loaded! physBase=0x%llx, virtBase=0x%llx, gEntryPoint=%p, ba_va=%p\n",
           ba->physBase, ba->virtBase, gEntryPoint, ba);
    command_register("rdload", "Safely copy RAMDisk to PA 0x805000000", cmd_rdload);
    command_register("kload", "Load HakiOS ARM64 Mach-O segments and start OLED Tracer", cmd_kload);
    command_register("kcheck", "Set loader checkpoint ID to pause at (0 = none)", cmd_kcheck);
}
