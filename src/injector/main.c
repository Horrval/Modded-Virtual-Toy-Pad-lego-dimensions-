/* LEGO Dimensions virtual Toy Pad - PS5 injector payload.
 *
 * Waits for LEGO Dimensions (PS4, CUSA00935 v01.23) to start, injects the hook module
 * (ldhook.bin) into the game process and redirects the game's libSceUsbd / scePadReadState
 * imports to it. Stays resident to persist the virtual tags in /data/ldmod.
 *
 * Send to etaHEN's ELF loader:  socat -u FILE:ldinject.elf TCP:<ps5-ip>:9021
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <ps5/kernel.h>


#include "../hook/ldhook.h"
#include "offsets.h"
#include "pt.h"
#include "blob.h"   /* LDHOOK_BIN / LDHOOK_BIN_len, generated from build/ldhook.bin */

#define DATA_DIR  "/data/ldmod"
#define TAG_DIR   DATA_DIR "/tags"
#define LOG_FILE  DATA_DIR "/ldinject.log"

static const char *TITLE_IDS[] = {"CUSA00935", "CUSA01176", 0}; /* US and Europe, the only build verified so far */

/* ---------------------------------------------------------------- utils */

typedef struct { char useless1[45]; char message[3075]; } notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
typedef struct { uint32_t app_id; uint64_t unknown1; uint32_t app_type; char title_id[10]; char unknown2[0x3c]; } app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

static void logf_(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    printf("[ldinject] %s\n", buf);
    FILE *f = fopen(LOG_FILE, "a");
    if (f) {
        time_t t = time(0);
        struct tm tm;
        localtime_r(&t, &tm);
        fprintf(f, "%02d:%02d:%02d %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, buf);
        fclose(f);
    }
}
#define LOG(...) logf_(__VA_ARGS__)

static void notify(const char *fmt, ...) {
    notify_request_t req;
    memset(&req, 0, sizeof req);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof req.message, fmt, ap);
    va_end(ap);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ------------------------------------------------------------- config */

static struct {
    uint32_t hold_ms, draw_text, notify_menu, force_fake, restore_pad, capture_selection;
    uint32_t combo;
    char combo_txt[64];
} cfg = {250, 1, 0, 0, 0, 0, 0xC00, "L1+R1"};

#define CONFIG_VERSION 6

/* ScePad button names accepted in menu_buttons= */
static const struct { const char *name; uint32_t bit; } BUTTONS[] = {
    {"L3", 0x2}, {"R3", 0x4}, {"OPTIONS", 0x8}, {"UP", 0x10}, {"RIGHT", 0x20}, {"DOWN", 0x40},
    {"LEFT", 0x80}, {"L2", 0x100}, {"R2", 0x200}, {"L1", 0x400}, {"R1", 0x800},
    {"TRIANGLE", 0x1000}, {"CIRCLE", 0x2000}, {"CROSS", 0x4000}, {"SQUARE", 0x8000},
    {"TOUCHPAD", 0x100000}, {0, 0}};

static uint32_t parse_combo(const char *txt) {
    uint32_t mask = 0;
    char tok[16];
    while (*txt) {
        int n = 0;
        while (*txt && *txt != '+' && *txt != '\r' && *txt != '\n' && n < 15) {
            char c = *txt++;
            if (c != ' ') tok[n++] = (c >= 'a' && c <= 'z') ? c - 32 : c;
        }
        tok[n] = 0;
        if (*txt == '+') txt++;
        else if (*txt) txt++;
        if (!n) continue;
        int found = 0;
        for (int i = 0; BUTTONS[i].name; i++)
            if (!strcmp(tok, BUTTONS[i].name)) { mask |= BUTTONS[i].bit; found = 1; }
        if (!found) { LOG("config: unknown button '%s' in menu_buttons", tok); return 0; }
    }
    return mask;
}

static void write_config(void) {
    FILE *f = fopen(DATA_DIR "/config.ini", "w");
    if (!f) return;
    fprintf(f, "# LEGO Dimensions - Virtual Toy Pad\n"
               "config_version=%d\n\n"
               "# Buttons that open/close the in-game menu, joined with '+'.\n"
               "# Names: L1 R1 L2 R2 L3 R3 CROSS CIRCLE SQUARE TRIANGLE UP DOWN LEFT RIGHT OPTIONS TOUCHPAD\n"
               "menu_buttons=%s\n"
               "# How long the buttons must be held to open the menu (milliseconds)\nhold_ms=%u\n\n"
               "# Draw the menu on screen with the game's debug text renderer (1/0)\ndraw_text=%u\n"
               "# Also show the highlighted menu entry as a system notification (1/0)\nnotify_menu=%u\n"
               "# Use the virtual Toy Pad even when a real one is plugged in (1/0)\nforce_fake=%u\n"
               "# Put back the figures from the last session when the game starts (1/0)\nrestore_pad=%u\n"
               "# Diagnostic capture of Characters UI (1/0; disabled by default)\ncapture_selection=%u\n",
            CONFIG_VERSION, cfg.combo_txt, cfg.hold_ms, cfg.draw_text, cfg.notify_menu, cfg.force_fake,
            cfg.restore_pad, cfg.capture_selection);
    fclose(f);
}

static void load_config(void) {
    FILE *f = fopen(DATA_DIR "/config.ini", "r");
    if (!f) { write_config(); return; }
    char line[256];
    unsigned ver = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned v;
        char txt[64];
        if (line[0] == '#') continue;
        if (sscanf(line, "config_version=%u", &v) == 1) ver = v;
        else if (sscanf(line, "hold_ms=%u", &v) == 1) cfg.hold_ms = v;
        else if (sscanf(line, "draw_text=%u", &v) == 1) cfg.draw_text = v;
        else if (sscanf(line, "notify_menu=%u", &v) == 1) cfg.notify_menu = v;
        else if (sscanf(line, "force_fake=%u", &v) == 1) cfg.force_fake = v;
        else if (sscanf(line, "restore_pad=%u", &v) == 1) cfg.restore_pad = v;
        else if (sscanf(line, "capture_selection=%u", &v) == 1) cfg.capture_selection = v;
        else if (sscanf(line, "menu_buttons=%63[^\r\n]", txt) == 1) {
            uint32_t m = parse_combo(txt);
            if (m) { cfg.combo = m; snprintf(cfg.combo_txt, sizeof cfg.combo_txt, "%s", txt); }
        }
    }
    fclose(f);
    if (ver < CONFIG_VERSION) {   /* old config (menu was on TRIANGLE): upgrade it */
        cfg.hold_ms = 250;
        cfg.combo = 0xC00;
        snprintf(cfg.combo_txt, sizeof cfg.combo_txt, "L1+R1");
        write_config();
        LOG("config upgraded to version %d", CONFIG_VERSION);
    }
}

/* ------------------------------------------------------- process lookup */

static int find_handle(pid_t pid, const char *lib, uint32_t *h);
static pid_t find_game(char title[10]) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t sz = 0;
    if (sysctl(mib, 4, 0, &sz, 0, 0)) return -1;
    void *buf = malloc(sz);
    if (!buf) return -1;
    pid_t found = -1;
    if (!sysctl(mib, 4, buf, &sz, 0, 0)) {
        for (char *p = buf; p < (char *)buf + sz;) {
            struct kinfo_proc *ki = (struct kinfo_proc *)p;
            p += ki->ki_structsize;
            if (strcmp(ki->ki_comm, "eboot.bin")) continue;
            app_info_t ai;
            memset(&ai, 0, sizeof ai);
            if (sceKernelGetAppInfo(ki->ki_pid, &ai)) continue;
            /* the title id offset differs between firmwares: search the whole record */
            const char *raw = (const char *)&ai;
            for (int i = 0; TITLE_IDS[i]; i++)
                for (size_t o = 0; o + 9 <= sizeof ai; o++)
                    if (!memcmp(raw + o, TITLE_IDS[i], 9)) {
                        found = ki->ki_pid;
                        memcpy(title, TITLE_IDS[i], 9);
                        title[9] = 0;
                        break;
                    }
            if (found < 0) {
                char cand[10] = {0};
                for (size_t o = 0; o + 9 <= sizeof ai; o++)
                    if (!memcmp(raw + o, "CUSA", 4)) { memcpy(cand, raw + o, 9); break; }
                static pid_t skip[32]; static int skip_n = 0; static pid_t vid_pid = -1;
                if (vid_pid == ki->ki_pid && cand[0]) { found = ki->ki_pid; memcpy(title, cand, 10); }
                else if (cand[0]) {
                    int seen = 0;
                    for (int k = 0, lim = skip_n < 32 ? skip_n : 32; k < lim; k++) if (skip[k] == ki->ki_pid) seen = 1;
                    uint32_t uh = 0;
                    if (!seen && !find_handle(ki->ki_pid, "libSceUsbd", &uh)) {
                        intptr_t b = kernel_dynlib_mapbase_addr(ki->ki_pid, 0);
                        uint8_t *rb = malloc(0x10000);
                        for (size_t off = 0x800000; b && rb && off < 0x3800000 && found < 0; off += 0x10000) {
                            int pr = kernel_get_vmem_protection(ki->ki_pid, b + (intptr_t)off, 0x1000);
                            if ((pr & (PROT_READ|PROT_WRITE|PROT_EXEC)) != PROT_READ) continue;
                            if (kernel_proc_copyout(ki->ki_pid, b + (intptr_t)off, rb, 0x10000)) continue;
                            for (size_t j = 0; j + 4 <= 0x10000; j++)
                                if (rb[j]==0x6f && rb[j+1]==0x0e && rb[j+2]==0x41 && rb[j+3]==0x02) {
                                    found = vid_pid = ki->ki_pid; memcpy(title, cand, 10);
                                    LOG("matched unknown region %s via Toy Pad VID/PID", title); break;
                                }
                        }
                        free(rb);
                    }
                    if (!seen && found < 0) skip[(skip_n++) & 31] = ki->ki_pid;
                }
            }
        }
    }
    free(buf);
    return found;
}

static int proc_alive(pid_t pid) {
    char title[10];
    return kernel_get_proc(pid) != 0 && find_game(title) == pid;
}

/* ------------------------------------------------------ symbol resolving */

static int find_handle(pid_t pid, const char *lib, uint32_t *h) {
    char name[64];
    const char *suffix[] = {".sprx", ".prx", "_web.sprx", "_sys.sprx", 0};
    for (int i = 0; suffix[i]; i++) {
        snprintf(name, sizeof name, "%s%s", lib, suffix[i]);
        if (!kernel_dynlib_handle(pid, name, h)) return 0;
    }
    return -1;
}

static intptr_t resolve(pid_t pid, const char *lib, const char *nid) {
    uint32_t h;
    intptr_t a = 0;
    if (!find_handle(pid, lib, &h)) a = kernel_dynlib_resolve(pid, h, nid);
    if (!a && !strcmp(lib, "libkernel")) {
        a = kernel_dynlib_resolve(pid, 0x1, nid);
        if (!a) a = kernel_dynlib_resolve(pid, 0x2001, nid);
    }
    return a;
}

/* ------------------------------------------------------------ injection */

static int verify_build(pid_t pid, intptr_t base) {
    uint8_t b[16];
    return kernel_proc_copyout(pid, base, b, sizeof b) ? -1 : 0;
}

static int write_got(pid_t pid, intptr_t addr, uint64_t val) {
    intptr_t page = addr & ~0x3FFFL;
    int prot = kernel_get_vmem_protection(pid, page, 0x4000);
    if (kernel_mprotect(pid, page, 0x4000, PROT_READ | PROT_WRITE)) LOG("mprotect GOT RW failed");
    int r = kernel_proc_copyin(pid, &val, addr, sizeof val);
    if (prot > 0) kernel_mprotect(pid, page, 0x4000, prot);
    uint64_t chk = 0;
    kernel_proc_copyout(pid, addr, &chk, sizeof chk);
    return (r || chk != val) ? -1 : 0;
}

/* tags saved on disk -> header library; returns count */
static int load_library(ld_header *h) {
    int n = 0;
    char path[128];
    for (uint32_t id = 1; id < 1300 && n < LD_LIB_MAX; id++) {
        snprintf(path, sizeof path, TAG_DIR "/%u.bin", id);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        if (read(fd, h->lib[n].data, LD_TAG_SIZE) == LD_TAG_SIZE) {
            h->lib[n].id = id;
            h->lib[n].used = 1;
            n++;
        }
        close(fd);
    }
    return n;
}

static void restore_pad(ld_header *h) {
    FILE *f = fopen(DATA_DIR "/pad.txt", "r");
    if (!f) return;
    int slot;
    unsigned id;
    while (fscanf(f, "%d=%u", &slot, &id) == 2) {
        if (slot < 0 || slot >= LD_MAX_SLOTS || !id) continue;
        int li = -1;
        for (int i = 0; i < LD_LIB_MAX; i++) if (h->lib[i].used && h->lib[i].id == id) { li = i; break; }
        if (li >= 0) ld_place_tag(&h->pad, slot, h->lib[li].data);
        else ld_place_id(&h->pad, slot, id);
    }
    fclose(f);
    /* the game reads the pad state after WAKE; drop the queued events, WAKE re-announces them */
    h->pad.q_head = h->pad.q_tail = 0;
}

long pt_call(pid_t pid, intptr_t addr, ...);

/* mmap RWX in the target. Must be called while attached. Temporarily raises the target's
 * privileges the same way elfldr does, then restores them. Returns 0 on failure. */
static intptr_t alloc_exec(pid_t pid, size_t size) {
    static const uint8_t allcaps[16] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    uint8_t caps[16];
    uint64_t authid = kernel_get_ucred_authid(pid);
    kernel_get_ucred_caps(pid, caps);
    kernel_set_ucred_caps(pid, allcaps);
    kernel_set_ucred_authid(pid, 0x4800000000010003L);

    const int rwx = PROT_READ | PROT_WRITE | PROT_EXEC;
    intptr_t mem = pt_mmap(pid, 0, size, rwx, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mem == -1 || !mem) {
        LOG("mmap RWX failed (errno %d), trying RW + mprotect", pt_errno(pid));
        mem = pt_mmap(pid, 0, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (mem != -1 && mem) {
            if (pt_mprotect(pid, mem, size, rwx)) {
                LOG("mprotect RWX failed (errno %d), trying kernel vm_entry", pt_errno(pid));
                kernel_mprotect(pid, mem, size, rwx);
            }
        }
    }
    kernel_set_ucred_authid(pid, authid);
    kernel_set_ucred_caps(pid, caps);
    if (mem == -1 || !mem) { LOG("remote mmap failed"); return 0; }
    int prot = kernel_get_vmem_protection(pid, mem, size);
    /* the PS4 process silently drops PROT_EXEC: force it on the vm_map entry from the kernel */
    for (int i = 0; i < 5 && !(prot & PROT_EXEC); i++) {
        if (kernel_mprotect(pid, mem, size, rwx)) LOG("kernel vm_entry mprotect failed (try %d)", i);
        prot = kernel_get_vmem_protection(pid, mem, size);
    }
    if (prot >= 0 && !(prot & PROT_EXEC)) {
        LOG("memory at 0x%lx is not executable (prot=%d)", (long)mem, prot);
        pt_munmap(pid, mem, size);
        return 0;
    }
    return mem;
}

static int write_code(pid_t pid, intptr_t addr, const void *buf, size_t len) {
    intptr_t page = addr & ~0x3FFFL;
    size_t span = ((addr + len + 0x3FFF) & ~0x3FFFL) - page;
    int prot = kernel_get_vmem_protection(pid, page, span);
    kernel_mprotect(pid, page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
    int r = kernel_proc_copyin(pid, buf, addr, len);
    if (prot > 0) kernel_mprotect(pid, page, span, prot);
    uint8_t chk[32];
    kernel_proc_copyout(pid, addr, chk, len);
    return (r || memcmp(chk, buf, len)) ? -1 : 0;
}

static int install_render_hook(pid_t pid, intptr_t base, intptr_t rcall_off, intptr_t rend_off, intptr_t tramp_off, intptr_t target) {
    uint8_t call[5], pad[16];
    kernel_proc_copyout(pid, base + rcall_off, call, 5);
    kernel_proc_copyout(pid, base + tramp_off, pad, 16);
    int32_t rel = (int32_t)(rend_off - (rcall_off + 5));
    int32_t cur;
    memcpy(&cur, call + 1, 4);
    if (call[0] != 0xE8) { LOG("render call site changed: %02x", call[0]); return -1; }
    if (cur != rel && cur != (int32_t)(tramp_off - (rcall_off + 5))) { LOG("render call target unexpected"); return -1; }
    /* trampoline: jmp qword [rip+0]; .quad target */
    uint8_t tr[14] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(tr + 6, &target, 8);
    int is_zero = 1, is_ours = (pad[0] == 0xFF && pad[1] == 0x25);
    for (int i = 0; i < 14; i++) if (pad[i]) is_zero = 0;
    if (!is_zero && !is_ours) { LOG("trampoline area not free"); return -1; }
    if (write_code(pid, base + tramp_off, tr, sizeof tr)) { LOG("trampoline write failed"); return -1; }
    int32_t nrel = (int32_t)(tramp_off - (rcall_off + 5));
    uint8_t ncall[5] = {0xE8};
    memcpy(ncall + 1, &nrel, 4);
    if (write_code(pid, base + rcall_off, ncall, 5)) { LOG("render call patch failed"); return -1; }
    LOG("render hook installed (trampoline 0x%lx -> 0x%lx)", (long)(base + tramp_off), (long)target);
    return 0;
}

/* inline hook on DrawCharacterIcon: replace "push rbp; mov rbp,rsp; push r15" with a jump to the capture stub */
static size_t get_text_end(pid_t pid, intptr_t base) {
    size_t last = 0;
    for (size_t off = 0x10000; off < 0x3800000; off += 0x10000) {
        int pr = kernel_get_vmem_protection(pid, base + (intptr_t)off, 0x1000);
        if (pr > 0 && (pr & PROT_EXEC)) last = off + 0x10000;
        else if (pr > 0 && (pr & PROT_READ) && !(pr & PROT_EXEC) && last > 0x1000000) break;
    }
    return (last > 0x100000) ? last : 0x2ad5730;
}
typedef struct { const uint8_t *pat; const uint8_t *mask; size_t len; int disp_off; int insn_end; intptr_t fallback; intptr_t out; int hits; } aob_req_t;
static void scan_text_multi(pid_t pid, intptr_t base, size_t text_end, aob_req_t *reqs, int nreqs) {
    const size_t bsz = 0x40000 + 64;
    uint8_t *buf = malloc(bsz);
    if (!buf) return;
    for (size_t pos = 0; pos < text_end; pos += 0x40000) {
        size_t want = (text_end - pos > bsz) ? bsz : (text_end - pos);
        if (want < 11) break;
        if (kernel_proc_copyout(pid, base + (intptr_t)pos, buf, want)) continue;
        size_t lim = (pos + 0x40000 < text_end) ? 0x40000 : (want - 10);
        for (size_t i = 0; i < lim; i++) {
            for (int r = 0; r < nreqs; r++) {
                size_t len = reqs[r].len;
                if (i + len > want) continue;
                const uint8_t *pat = reqs[r].pat, *mask = reqs[r].mask;
                size_t k = 0;
                for (; k < len; k++) if ((!mask || mask[k]) && buf[i + k] != pat[k]) break;
                if (k == len) {
                    intptr_t m = (intptr_t)(pos + i);
                    if (reqs[r].disp_off >= 0) {
                        int32_t disp = 0;
                        memcpy(&disp, buf + i + reqs[r].disp_off, 4);
                        m = m + reqs[r].insn_end + (intptr_t)disp;
                    }
                    reqs[r].out = m; reqs[r].hits++;
                }
            }
        }
    }
    free(buf);
}
static intptr_t scan_proc_aob(pid_t pid, intptr_t base, size_t start, size_t end, const uint8_t *pat, const uint8_t *mask, size_t len) {
    const size_t bsz = 0x10000 + 64;
    uint8_t *buf = malloc(bsz);
    if (!buf) return -1;
    intptr_t hit = -1; int hits = 0;
    for (size_t pos = start; pos < end; pos += 0x10000) {
        size_t want = (end - pos > bsz) ? bsz : (end - pos);
        if (want < len) break;
        if (kernel_proc_copyout(pid, base + (intptr_t)pos, buf, want)) continue;
        size_t lim = (pos + 0x10000 < end) ? 0x10000 : (want - len + 1);
        for (size_t i = 0; i < lim && i + len <= want; i++) {
            size_t k = 0;
            for (; k < len; k++) if ((!mask || mask[k]) && buf[i + k] != pat[k]) break;
            if (k == len) { hit = (intptr_t)(pos + i); hits++; }
        }
    }
    free(buf);
    return (hits == 1) ? hit : -1;
}
static intptr_t resolve_proc_rip(pid_t pid, intptr_t base, size_t start, size_t end, const uint8_t *pat, const uint8_t *mask, size_t len, size_t disp_off, size_t insn_end_off, intptr_t fallback) {
    intptr_t m = scan_proc_aob(pid, base, start, end, pat, mask, len);
    if (m < 0) return fallback;
    int32_t disp = 0;
    if (kernel_proc_copyout(pid, base + m + (intptr_t)disp_off, &disp, 4)) return fallback;
    return m + (intptr_t)insn_end_off + (intptr_t)disp;
}
static intptr_t find_rx_cave(pid_t pid, intptr_t base, size_t text_end, intptr_t fallback) {
    uint8_t buf[0x4000];
    size_t pg = (text_end >= 0x4000) ? (text_end - 0x4000) : 0;
    if (!(kernel_get_vmem_protection(pid, base + (intptr_t)pg, 0x4000) & PROT_EXEC)) return fallback;
    if (kernel_proc_copyout(pid, base + (intptr_t)pg, buf, sizeof buf)) return fallback;
    for (size_t i = 0x10; i + 0x80 <= sizeof buf; i += 0x10)
        if (buf[i]==0xFF && buf[i+1]==0x25 && !buf[i+2] && !buf[i+3] && !buf[i+4] && !buf[i+5])
            return (intptr_t)(pg + i);
    size_t last = 0;
    for (size_t i = sizeof buf; i > 0; i--)
        if (buf[i - 1] != 0x00 && buf[i - 1] != 0x90) { last = i; break; }
    size_t cave = (last + 0x1F) & ~0xFUL;
    return (cave + 0x80 <= sizeof buf) ? (intptr_t)(pg + cave) : fallback;
}
static intptr_t find_got_delta(pid_t pid, intptr_t base, uint64_t getdev_fn, intptr_t fallback_got0) {
    uint8_t buf[0x4000];
    intptr_t hit = -1; int hits = 0;
    size_t start = (fallback_got0 > 0x40000) ? ((size_t)(fallback_got0 - 0x40000) & ~0x3FFFUL) : 0;
    size_t end = (size_t)fallback_got0 + 0x40000;
    for (size_t pg = start; pg < end; pg += 0x4000) {
        int pr = kernel_get_vmem_protection(pid, base + (intptr_t)pg, 0x4000);
        if ((pr & (PROT_READ|PROT_WRITE|PROT_EXEC)) != (PROT_READ|PROT_WRITE)) continue;
        if (kernel_proc_copyout(pid, base + (intptr_t)pg, buf, sizeof buf)) continue;
        for (size_t j = 0; j + 8 <= sizeof buf; j += 8)
            if (*(uint64_t *)(buf + j) == getdev_fn) { hit = (intptr_t)(pg + j); hits++; }
    }
    return (hits == 1) ? (hit - fallback_got0) : 0;
}
static int install_dci_hook(pid_t pid, intptr_t base, intptr_t dci_off, intptr_t tramp_off, intptr_t target) {
    static const uint8_t prologue[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    uint8_t cur[6], pad[16];
    kernel_proc_copyout(pid, base + dci_off, cur, 6);
    kernel_proc_copyout(pid, base + tramp_off, pad, 16);
    if (memcmp(cur, prologue, 6) && !(cur[0] == 0xE9)) { LOG("DrawCharacterIcon prologue changed"); return -1; }
    int is_zero = 1;
    for (int i = 0; i < 14; i++) if (pad[i]) is_zero = 0;
    if (!is_zero && !(pad[0] == 0xFF && pad[1] == 0x25)) { LOG("trampoline 2 area not free"); return -1; }
    uint8_t tr[14] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(tr + 6, &target, 8);
    if (write_code(pid, base + tramp_off, tr, sizeof tr)) { LOG("trampoline 2 write failed"); return -1; }
    int32_t rel = (int32_t)(tramp_off - (dci_off + 5));
    uint8_t jmp[6] = {0xE9, 0, 0, 0, 0, 0x90};
    memcpy(jmp + 1, &rel, 4);
    if (write_code(pid, base + dci_off, jmp, 6)) { LOG("DrawCharacterIcon patch failed"); return -1; }
    LOG("icon capture hook installed");
    return 0;
}

/* generic version of install_dci_hook for any function starting with push rbp; mov rbp,rsp; push r15 */
static int install_prologue_hook(pid_t pid, intptr_t base, intptr_t fn_off, intptr_t tramp_off, intptr_t target) {
    static const uint8_t prologue[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    uint8_t cur[6], pad[16];
    kernel_proc_copyout(pid, base + fn_off, cur, 6);
    kernel_proc_copyout(pid, base + tramp_off, pad, 16);
    if (memcmp(cur, prologue, 6) && cur[0] != 0xE9) { LOG("prologue at +0x%lx changed", (long)fn_off); return -1; }
    int is_zero = 1;
    for (int i = 0; i < 14; i++) if (pad[i]) is_zero = 0;
    if (!is_zero && !(pad[0] == 0xFF && pad[1] == 0x25)) { LOG("trampoline at +0x%lx not free", (long)tramp_off); return -1; }
    uint8_t tr[14] = {0xFF, 0x25, 0, 0, 0, 0};
    memcpy(tr + 6, &target, 8);
    if (write_code(pid, base + tramp_off, tr, sizeof tr)) return -1;
    int32_t rel = (int32_t)(tramp_off - (fn_off + 5));
    uint8_t jmp[6] = {0xE9, 0, 0, 0, 0, 0x90};
    memcpy(jmp + 1, &rel, 4);
    if (write_code(pid, base + fn_off, jmp, 6)) return -1;
    LOG("prologue hook installed at +0x%lx", (long)fn_off);
    return 0;
}

static intptr_t inject(pid_t pid, intptr_t base) {
    ld_header *h = (ld_header *)LDHOOK_BIN;
    if (h->magic != LDH_MAGIC || h->version != LDH_VERSION) { LOG("bad blob"); return 0; }
    size_t size = (h->size + 0x3FFF) & ~0x3FFFUL;
    uint8_t *img = calloc(1, size);
    memcpy(img, LDHOOK_BIN, LDHOOK_BIN_len);
    h = (ld_header *)img;

    /* resolve the real import targets */
    for (int i = 0; i < H_COUNT; i++) {
        const ld_import *im = &LD_IMPORTS[i];
        intptr_t a = resolve(pid, im->lib, im->nid);
        uint64_t got = 0;
        kernel_proc_copyout(pid, base + im->got, &got, sizeof got);
        if (!a) { LOG("cannot resolve %s (GOT=0x%lx)", im->name, (long)got); free(img); return 0; }
        if (got != (uint64_t)a) LOG("%s: GOT 0x%lx != resolved 0x%lx (lazy binding?)", im->name, (long)got, (long)a);
        h->orig[i] = a;
    }
    h->fn.usleep = resolve(pid, LD_USLEEP.lib, LD_USLEEP.nid);
    size_t text_end = get_text_end(pid, base);
    intptr_t cave_off = find_rx_cave(pid, base, text_end, LD_OFF_TRAMPOLINE);
    aob_req_t reqs[] = {
        {(const uint8_t[]){0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x81,0xec,0x68,0x02,0x00,0x00,0x48,0x89,0xfb,0x84}, NULL, 24, -1, 0, LD_OFF_DBG_PRINTF, 0, 0},
        {(const uint8_t[]){0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x81,0xec,0xf8,0x01,0x00,0x00,0x49,0x89,0xd4,0x89}, NULL, 24, -1, 0, LD_OFF_LINE_PRINT, 0, 0},
        {(const uint8_t[]){0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec,0x18,0x48,0x8b,0x05,0,0,0,0,0x48,0x8b,0x00,0x48,0x89,0x45,0xd0,0x48,0x8d,0x05,0,0,0,0,0x48,0x8b,0x00,0x83,0xb8,0xd0}, (const uint8_t[]){1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1,1,1}, 44, -1, 0, LD_OFF_RENDER_TARGET, 0, 0},
        {(const uint8_t[]){0x8d,0x75,0xdc,0xe8,0,0,0,0,0xe8,0,0,0,0,0x49,0x8b,0x07,0x48,0x8b,0x78,0x28,0xe8}, (const uint8_t[]){1,1,1,1,0,0,0,0,1,0,0,0,0,1,1,1,1,1,1,1,1}, 21, -1, 0, LD_OFF_RENDER_CALL - 8, 0, 0},
        {(const uint8_t[]){0x8b,0x30,0x85,0xf6,0x7e,0x25,0x48,0x8d,0x05,0,0,0,0,0xc5,0xfa,0x10,0x00}, (const uint8_t[]){1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1}, 17, 9, 13, LD_OFF_DBG_SCALE, 0, 0},
        {(const uint8_t[]){0x75,0x37,0xdc,0x01,0x8b,0x00,0x48,0x8d,0x0d,0,0,0,0,0x8b,0x11,0x89,0x55}, (const uint8_t[]){1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1}, 17, 9, 13, LD_OFF_DBG_COLOR, 0, 0},
        {(const uint8_t[]){0x02,0x66,0x44,0x8b,0x33,0x66,0xc7,0x03,0x01,0x00,0x4c,0x8d,0x3d,0,0,0,0,0x45,0x8a,0x27,0x41,0xc6,0x07,0x01,0xf7}, (const uint8_t[]){1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1,1,1,1,1}, 25, 13, 17, LD_OFF_FLAG_RENDER, 0, 0},
        {(const uint8_t[]){0x48,0x8d,0x05,0,0,0,0,0x80,0x38,0x00,0x0f,0x84,0x0a,0x01,0x00,0x00,0x48,0x8d,0x05,0,0,0,0,0x8a,0x00,0x84,0xc0}, (const uint8_t[]){1,1,1,0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1}, 27, 3, 7, LD_OFF_DBG_FLAG_A, 0, 0},
        {(const uint8_t[]){0x48,0x8d,0x05,0,0,0,0,0x80,0x38,0x00,0x0f,0x84,0x0a,0x01,0x00,0x00,0x48,0x8d,0x05,0,0,0,0,0x8a,0x00,0x84,0xc0}, (const uint8_t[]){1,1,1,0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1}, 27, 19, 23, LD_OFF_DBG_FLAG_B, 0, 0},
        {(const uint8_t[]){0xda,0xe8,0,0,0,0,0x48,0x8d,0x1d,0,0,0,0,0xc5,0xfa,0x10,0x03}, (const uint8_t[]){1,1,0,0,0,0,1,1,1,0,0,0,0,1,1,1,1}, 17, 9, 13, LD_OFF_DBG_CURSOR, 0, 0},
        {(const uint8_t[]){0x31,0xc0,0x4c,0x89,0xf7,0xe8,0,0,0,0,0x48,0x8d,0x05,0,0,0,0,0xc5,0xfa,0x10,0x00,0xc5,0xfa,0x58,0x43}, (const uint8_t[]){1,1,1,1,1,1,0,0,0,0,1,1,1,0,0,0,0,1,1,1,1,1,1,1,1}, 25, 13, 17, LD_OFF_DBG_LINEH, 0, 0},
        {(const uint8_t[]){0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec,0x38,0x45,0x89,0xce,0x45,0x89,0xc5,0x41,0x89,0xcc,0xc5,0xfa,0x11,0x45,0xb4,0x48}, NULL, 26, -1, 0, LD_OFF_DRAW_CHAR_ICON + 6, 0, 0},
        {(const uint8_t[]){0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x81,0xec,0xd8,0x01,0x00,0x00,0x45,0x89,0xce}, NULL, 17, -1, 0, LD_OFF_ICON_DRAW + 6, 0, 0},
        {(const uint8_t[]){0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x81,0xec,0x18,0x01,0x00,0x00,0x49,0x89,0xf5}, NULL, 17, -1, 0, LD_OFF_SELECTION_DRAW + 6, 0, 0},
        {(const uint8_t[]){0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x81,0xec,0x98,0x00,0x00,0x00,0x45,0x89,0xc4,0x41,0x89,0xd6,0x89,0xb5,0x78,0xff,0xff,0xff}, NULL, 32, -1, 0, LD_OFF_DRAW_UI_SPRITE, 0, 0},
        {(const uint8_t[]){0xff,0xff,0x48,0x89,0x45,0x90,0x48,0x8d,0x05,0,0,0,0,0x48,0x8b,0x38,0x4c,0x89}, (const uint8_t[]){1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1,1}, 18, 9, 13, LD_OFF_ICON_HOLDER, 0, 0},
        {(const uint8_t[]){0x89,0xb5,0x88,0xee,0xff,0xff,0x48,0x8d,0x05,0,0,0,0,0x48,0x8b,0x38,0x48}, (const uint8_t[]){1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1}, 17, 9, 13, LD_OFF_ICON_WIDGET, 0, 0},
        {(const uint8_t[]){0x8d,0xa3,0x98,0x00,0x00,0x00,0x48,0x8d,0x05,0,0,0,0,0x48,0x8b,0x38,0xb9}, (const uint8_t[]){1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1}, 17, 9, 13, LD_OFF_SELECTION_MENU_PTR, 0, 0},
        {(const uint8_t[]){0x0f,0x84,0x04,0x01,0x00,0x00,0x4c,0x8d,0x3d,0,0,0,0,0xc4,0xc1,0x78,0x28}, (const uint8_t[]){1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1}, 17, 9, 13, LD_OFF_CAM_MAT, 0, 0},
        {(const uint8_t[]){0xc6,0x80,0x8c,0x00,0x00,0x00,0x01,0x66,0xc7,0x80,0xe8,0x01,0x00,0x00,0x00,0x00,0x48,0x8d,0x0d,0,0,0,0,0xc5,0xf8,0x10,0x01,0xc5,0xf8,0x11,0x80,0x10,0x01,0x00,0x00,0x49}, (const uint8_t[]){1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,1,1}, 36, 19, 23, LD_OFF_CAM_POS, 0, 0},
    };
    scan_text_multi(pid, base, text_end, reqs, 20);
    for (int r = 0; r < 20; r++) if (reqs[r].hits != 1) reqs[r].out = reqs[r].fallback;
    intptr_t dbg_off = reqs[0].out, line_off = reqs[1].out, rend_off = reqs[2].out, rcall_off = reqs[3].out + 8;
    intptr_t dscale_off = reqs[4].out, dcol_off = reqs[5].out, flg_off = reqs[6].out, dfa_off = reqs[7].out, dfb_off = reqs[8].out, dcur_off = reqs[9].out, dlh_off = reqs[10].out;
    intptr_t dci_off = reqs[11].out - 6, icondraw_off = reqs[12].out - 6, seldraw_off = reqs[13].out - 6, uisprite_off = reqs[14].out;
    intptr_t iconholder_off = reqs[15].out, iconw_off = reqs[16].out, selm_off = reqs[17].out, cmat_off = reqs[18].out, cpos_off = reqs[19].out;
    intptr_t camworld_base = resolve_proc_rip(pid, base, (size_t)icondraw_off, (size_t)icondraw_off + 0x200, (const uint8_t[]){0x48,0x8d,0x3d,0,0,0,0,0x48,0x8b,0x07,0xff}, (const uint8_t[]){1,1,1,0,0,0,0,1,1,1,1}, 11, 3, 7, -1);
    intptr_t camworld_off = (camworld_base >= 0) ? (camworld_base + 0x10) : LD_OFF_CAM_WORLD;
    intptr_t hudret_off = icondraw_off + (LD_OFF_HUD_ICON_RET - LD_OFF_ICON_DRAW);
    h->fn.dbg_printf = base + dbg_off; h->fn.dbg_flag_a = base + dfa_off; h->fn.dbg_flag_b = base + dfb_off;
    h->fn.dbg_cursor = base + dcur_off; h->fn.dbg_lineh = base + dlh_off; h->fn.dbg_scale = base + dscale_off; h->fn.dbg_color = base + dcol_off;
    h->fn.pthread_create = resolve(pid, "libkernel", "6UgtwV+0zb4");
    h->fn.line_print = base + line_off; h->fn.flag_render = base + flg_off; h->fn.orig_render = base + rend_off;
    LOG("Universal AoB (text_end=0x%zx cave=+0x%lx rcall=+0x%lx): dci=+0x%lx icon=+0x%lx sel=+0x%lx ui=+0x%lx cam=+0x%lx", text_end, (long)cave_off, (long)rcall_off, (long)dci_off, (long)icondraw_off, (long)seldraw_off, (long)uisprite_off, (long)camworld_off);
    h->fn.draw_char_icon = base + dci_off;
    h->fn.icon_widget = base + iconw_off;
    h->fn.cam_mat = base + cmat_off;
    h->fn.cam_pos = base + cpos_off;
    h->fn.dci_resume = base + dci_off + 6;
    h->fn.icon_draw = base + icondraw_off;
    h->fn.icon_resume = base + icondraw_off + 6;
    h->fn.sel_resume = base + seldraw_off + 6;
    h->fn.draw_ui_sprite = base + uisprite_off;
    h->fn.selection_menu = base + selm_off;
    h->fn.hud_icon_ret = base + hudret_off;
    h->fn.icon_holder = base + iconholder_off;
    h->fn.cam_world = base + camworld_off;
    h->grid.cols = 8; h->grid.rows = 4;
    h->grid.dist = 1.2f; h->grid.scale = 0.064f; h->grid.sel_scale = 1.15f;
    h->grid.ox = -0.49f; h->grid.oy = 0.24f; h->grid.dx = 0.140f; h->grid.dy = 0.145f;
    h->border.enable = 2;
    h->border.x_mul = 1.19f; h->border.y_mul = 2.15f;
    h->border.x_add = 0.0f; h->border.y_add = 0.0057f;
    h->border.normal_scale = 0.111f; h->border.selected_scale = 0.128f;
    h->border.alpha = 1.0f;
    h->border.selected_icon_x = 0.006f;
    h->border.selected_icon_y = -0.005f;
    h->itest.scale = 0.23f; h->itest.dist = 3.0f; h->itest.alpha = 1.0f; h->itest.step = 0.5f;
    h->itest.char_id = 1; h->itest.count = 1;
    LOG("scePthreadCreate=0x%lx usleep=0x%lx", (long)h->fn.pthread_create, (long)h->fn.usleep);
    h->opt_hold_ms = cfg.hold_ms;
    h->opt_combo = cfg.combo;
    h->opt_flags = (cfg.draw_text ? 1 : 0) | (cfg.force_fake ? 2 : 0);
    ld_pad_init(&h->pad, (uint32_t)time(0) * 2654435761u);
    int nlib = load_library(h);
    if (cfg.restore_pad) restore_pad(h);
    LOG("library: %d saved tags", nlib);
    if (pt_attach(pid)) { LOG("pt_attach failed"); free(img); return 0; }
    intptr_t mem = alloc_exec(pid, size);
    int ok = 0;
    if (mem) {
        if (kernel_proc_copyin(pid, img, mem, size)) LOG("copyin blob failed");
        else {
            long r = pt_call(pid, mem + h->ping_off);
            LOG("blob at 0x%lx (%zu bytes) prot=%d ping=0x%lx", (long)mem, size,
                kernel_get_vmem_protection(pid, mem, size), r);
            ok = (r == LDH_PING);
        }
        if (!ok) pt_munmap(pid, mem, size);
    }
    if (ok) {
        /* code patches while the game is stopped by ptrace, so no thread runs half-written code */
        if (install_render_hook(pid, base, rcall_off, rend_off, cave_off, mem + h->render_off)) LOG("render hook not installed (menu will be invisible)");
        if (install_dci_hook(pid, base, dci_off, cave_off + 0x20, mem + h->dci_off)) LOG("icon capture hook not installed");
        if (install_prologue_hook(pid, base, icondraw_off, cave_off + 0x40, mem + h->icap_off))
            LOG("full icon capture hook not installed");
        if (cfg.capture_selection) {
            if (install_prologue_hook(pid, base, seldraw_off,
                                      cave_off + 0x60, mem + h->sel_off))
                LOG("Characters selection diagnostic hook not installed");
            else LOG("Characters selection diagnostic capture enabled");
        }
    }
    pt_detach(pid, 0);
    if (!ok) { LOG("aborting: blob is not executable in the game process (game left untouched)"); free(img); return 0; }

    /* redirect the imports */
    intptr_t got_delta = find_got_delta(pid, base, (uint64_t)h->orig[H_GetDeviceList], LD_IMPORTS[H_GetDeviceList].got);
    uint64_t pad_got = 0;
    kernel_proc_copyout(pid, base + LD_IMPORTS[H_PadReadState].got + got_delta, &pad_got, 8);
    if (pad_got != (uint64_t)h->orig[H_PadReadState]) {
        LOG("GOT order check failed at delta=0x%lx (PadReadState 0x%lx != 0x%lx), falling back to 0", (long)got_delta, (long)pad_got, (long)h->orig[H_PadReadState]);
        got_delta = 0;
    } else LOG("GOT delta verified: +0x%lx (PadReadState matched)", (long)got_delta);
    for (int i = 0; i < H_COUNT; i++) {
        uint64_t cur_got = 0;
        kernel_proc_copyout(pid, base + LD_IMPORTS[i].got + got_delta, &cur_got, 8);
        if (cur_got != (uint64_t)h->orig[i])
            LOG("GOT slot %s (+0x%lx) holds 0x%lx != 0x%lx (lazy PLT?)", LD_IMPORTS[i].name, (long)(LD_IMPORTS[i].got + got_delta), (long)cur_got, (long)h->orig[i]);
        if (write_got(pid, base + LD_IMPORTS[i].got + got_delta, mem + h->hook_off[i]))
            LOG("GOT patch failed for %s", LD_IMPORTS[i].name);
    }
    free(img);
    return mem;
}

/* already injected in this process? (payload re-sent while the game runs) */
static intptr_t find_existing(pid_t pid, intptr_t base) {
    uint64_t got = 0;
    kernel_proc_copyout(pid, base + LD_IMPORTS[H_GetDeviceList].got, &got, sizeof got);
    const ld_header *h = (const ld_header *)LDHOOK_BIN;
    intptr_t mem = (intptr_t)got - h->hook_off[H_GetDeviceList];
    uint32_t hdr[2] = {0, 0};
    if (kernel_proc_copyout(pid, mem, hdr, sizeof hdr) || hdr[0] != LDH_MAGIC) return 0;
    /* A previous hook layout must never be monitored with the current struct offsets. */
    if (hdr[1] != LDH_VERSION) return -1;
    return mem;
}

/* --------------------------------------------------------- persistence */

static void save_state(pid_t pid, intptr_t mem) {
    static ld_header h; /* big: keep off the stack */
    if (kernel_proc_copyout(pid, mem, &h, sizeof h)) return;
    mkdir(DATA_DIR, 0777);
    mkdir(TAG_DIR, 0777);
    for (int i = 0; i < LD_LIB_MAX; i++) {
        ld_libtag *t = &h.lib[i];
        if (!t->used || !t->dirty) continue;
        char path[128];
        snprintf(path, sizeof path, TAG_DIR "/%u.bin", t->id);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) { write(fd, t->data, LD_TAG_SIZE); close(fd); }
        uint8_t zero = 0;
        kernel_proc_copyin(pid, &zero, mem + offsetof(ld_header, lib) + i * sizeof(ld_libtag) + offsetof(ld_libtag, dirty), 1);
    }
    FILE *f = fopen(DATA_DIR "/pad.txt", "w");
    if (f) {
        for (int s = 0; s < LD_MAX_SLOTS; s++)
            if (h.pad.fig[s].used) fprintf(f, "%d=%u\n", s, h.pad.fig[s].id);
        fclose(f);
    }
}

static void monitor(pid_t pid, intptr_t mem, intptr_t base) {
    uint32_t seq = 0, last_open = 0, last_cmds = 0;
    uint64_t last_notify = 0, last_save = 0;
    char last_line[96] = "";
    int reported = 0;
    uint64_t last_status = 0;
    uint32_t sniff_done = 0;
    kernel_proc_copyout(pid, mem + offsetof(ld_header, sniff_n), &sniff_done, 4);
    sniff_done = 0;
    while (proc_alive(pid)) {
        struct {
            uint32_t seq, open;
            char line[96];
            uint32_t passthrough, fake_opened, usb_cmds, pad_calls, pump, delivered;
        } s;
        if (kernel_proc_copyout(pid, mem + offsetof(ld_header, state_seq), &s, sizeof s)) break;
        uint64_t t = now_ms();
        if (t - last_status > 10000) {
            last_status = t;
            LOG("status: opened=%u cmds=%u delivered=%u pump=%u pad_calls=%u passthrough=%u menu=%u seq=%u", s.fake_opened,
                s.usb_cmds, s.delivered, s.pump, s.pad_calls, s.passthrough, s.open, s.seq);
        }
        if (!reported && s.usb_cmds > 0) {
            reported = 1;
            LOG("game is talking to the virtual Toy Pad (fake_opened=%u)", s.fake_opened);
            notify("Virtual Toy Pad connected!\nPress %s to open the menu.", cfg.combo_txt);
        }
        if (s.passthrough && !last_cmds) { LOG("real Toy Pad detected: emulation disabled"); last_cmds = 1; }
        if (cfg.notify_menu) {
            if (s.open && !last_open) last_line[0] = 0;
            if (s.open && strncmp(s.line, last_line, sizeof last_line) && t - last_notify > 600) {
                memcpy(last_line, s.line, sizeof last_line);
                last_notify = t;
                notify("%s", s.line);
            }
        }
        last_open = s.open;
        if (s.seq != seq && t - last_save > 1500) {
            seq = s.seq;
            last_save = t;
            save_state(pid, mem);
        }
        /* developer channel: poke.cmd = "<blob offset hex> <hex bytes>" per line, peek.cmd = "<off> <len>" */
        {
            FILE *pc = fopen(DATA_DIR "/poke.cmd", "r");
            if (pc) {
                char ln[512];
                while (fgets(ln, sizeof ln, pc)) {
                    unsigned long off; char hex[400];
                    if (sscanf(ln, "%lx %399s", &off, hex) != 2) continue;
                    uint8_t b[200]; size_t n = 0;
                    for (size_t i = 0; hex[i] && hex[i + 1] && n < sizeof b; i += 2) {
                        unsigned v; sscanf(hex + i, "%2x", &v); b[n++] = (uint8_t)v;
                    }
                    if (off + n <= LDHOOK_BIN_len + 0x20000) kernel_proc_copyin(pid, b, mem + off, n);
                }
                fclose(pc);
                unlink(DATA_DIR "/poke.cmd");
            }
            pc = fopen(DATA_DIR "/peek.cmd", "r");
            if (pc) {
                unsigned long off, len;
                char kind[4] = "R";
                /* "<off> <len>" = blob relative, "A <addr> <len>" = absolute, "B <off> <len>" = eboot relative */
                long pos = ftell(pc);
                if (fscanf(pc, "%1[AB]", kind) != 1) { fseek(pc, pos, SEEK_SET); kind[0] = 'R'; }
                if (fscanf(pc, "%lx %lx", &off, &len) == 2 && len <= 0x10000) {
                    static uint8_t pb[0x10000];
                    intptr_t at = kind[0] == 'A' ? (intptr_t)off : kind[0] == 'B' ? base + off : mem + off;
                    memset(pb, 0xEE, len);
                    kernel_proc_copyout(pid, at, pb, len);
                    FILE *po = fopen(DATA_DIR "/peek.bin", "wb");
                    if (po) { fwrite(pb, 1, len, po); fclose(po); }
                }
                fclose(pc);
                unlink(DATA_DIR "/peek.cmd");
            }
        }
        /* drain the USB sniffer ring */
        uint32_t sn = 0;
        kernel_proc_copyout(pid, mem + offsetof(ld_header, sniff_n), &sn, 4);
        if (sn != sniff_done) {
            FILE *f = fopen(DATA_DIR "/usb_sniff.log", "a");
            if (sn - sniff_done > LD_SNIFF_MAX) { if (f) fprintf(f, "... %u entries lost\n", sn - sniff_done - LD_SNIFF_MAX); sniff_done = sn - LD_SNIFF_MAX; }
            for (; sniff_done != sn; sniff_done++) {
                uint8_t e[36];
                kernel_proc_copyout(pid, mem + offsetof(ld_header, sniff) + (sniff_done % LD_SNIFF_MAX) * 36, e, 36);
                if (!f) continue;
                fprintf(f, "%llu %s %s ", (unsigned long long)t, e[1] ? "REAL" : "VIRT", e[0] ? "IN " : "OUT");
                for (int k = 0; k < e[2]; k++) fprintf(f, "%02x", e[4 + k]);
                fprintf(f, "\n");
            }
            if (f) fclose(f);
        }
        usleep(100 * 1000);
    }
    LOG("game exited");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    mkdir(DATA_DIR, 0777);
    mkdir(TAG_DIR, 0777);
    load_config();
    {
        FILE *pf = fopen(DATA_DIR "/ldinject.pid", "r");
        int old = 0;
        if (pf) { if (fscanf(pf, "%d", &old) != 1) old = 0; fclose(pf); }
        if (old > 0 && old != getpid() && kernel_get_proc(old)) {
            LOG("stopping previous injector pid %d", old);
            kill(old, SIGKILL);
        }
        pf = fopen(DATA_DIR "/ldinject.pid", "w");
        if (pf) { fprintf(pf, "%d\n", getpid()); fclose(pf); }
    }
    LOG("started (blob %u bytes)", (unsigned)LDHOOK_BIN_len);
    notify("LEGO Dimensions: Virtual Toy Pad is active.\nStart the game.");
    for (;;) {
        char title[10];
        pid_t pid = find_game(title);
        if (pid <= 0) { usleep(250 * 1000); continue; }
        LOG("found %s pid %d", title, pid);
        intptr_t base = kernel_dynlib_mapbase_addr(pid, 0);
        /* wait until the executable is mapped and relocated */
        for (int i = 0; i < 100 && (!base || verify_build(pid, base)); i++) {
            usleep(100 * 1000);
            base = kernel_dynlib_mapbase_addr(pid, 0);
        }
        if (!base || verify_build(pid, base)) {
            LOG("unsupported build or base not found (base=0x%lx)", (long)base);
            notify("LEGO Dimensions: unsupported game version (v1.23 required).");
            while (proc_alive(pid)) sleep(1);
            continue;
        }
        /* wait for the dynamic linker to bind the imports we are going to replace */
        for (int i = 0; i < 200; i++) {
            uint64_t got = 0;
            intptr_t want = resolve(pid, LD_IMPORTS[H_GetDeviceList].lib, LD_IMPORTS[H_GetDeviceList].nid);
            kernel_proc_copyout(pid, base + LD_IMPORTS[H_GetDeviceList].got, &got, sizeof got);
            if (want && (got == (uint64_t)want || find_existing(pid, base))) break;
            usleep(50 * 1000);
        }
#ifdef PROBE_ONLY
        LOG("PROBE: base=0x%lx build verified", (long)base);
        for (int i = 0; i < H_COUNT; i++) {
            uint64_t got = 0;
            kernel_proc_copyout(pid, base + LD_IMPORTS[i].got, &got, sizeof got);
            LOG("PROBE: %-28s GOT=0x%lx resolved=0x%lx", LD_IMPORTS[i].name, (long)got,
                (long)resolve(pid, LD_IMPORTS[i].lib, LD_IMPORTS[i].nid));
        }
        LOG("PROBE: usleep=0x%lx existing=0x%lx", (long)resolve(pid, LD_USLEEP.lib, LD_USLEEP.nid), (long)find_existing(pid, base));
        { uint32_t hh; for (const char **l = (const char *[]){"libkernel", "libSceUsbd", "libScePad", 0}; *l; l++)
            LOG("PROBE: handle %s -> %d (%u)", *l, find_handle(pid, *l, &hh), hh); }
        notify("LD probe finished, see %s", LOG_FILE);
        return 0;
#endif
        load_config();
        intptr_t mem = find_existing(pid, base);
        if (mem < 0) {
            LOG("incompatible Virtual Toy Pad already active; restart game before upgrading");
            notify("LEGO Dimensions: close and restart the game to update the mod.");
            while (proc_alive(pid)) sleep(1);
            continue;
        }
        if (mem) LOG("already injected at 0x%lx, monitoring", (long)mem);
        else {
            uint64_t got = 0;
            intptr_t original = resolve(pid, LD_IMPORTS[H_GetDeviceList].lib,
                                        LD_IMPORTS[H_GetDeviceList].nid);
            kernel_proc_copyout(pid, base + LD_IMPORTS[H_GetDeviceList].got, &got, sizeof got);
            if (!original || got != (uint64_t)original) {
                LOG("USB GOT already modified or unresolved (0x%lx != 0x%lx); refusing duplicate injection",
                    (long)got, (long)original);
                notify("LEGO Dimensions: restart game before changing Virtual Toy Pad versions.");
                while (proc_alive(pid)) sleep(1);
                continue;
            }
            mem = inject(pid, base);
        }
        if (!mem) {
            notify("LEGO Dimensions: failed to inject the Virtual Toy Pad (see %s)", LOG_FILE);
            while (proc_alive(pid)) sleep(1);
            continue;
        }
        monitor(pid, mem, base);
    }
    return 0;
}
