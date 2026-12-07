/* DOS, BIOS and DPMI services (software interrupts). The game runs as a flat 32-bit program like it did under DOS/4GW. */
#include "host.h"
#include "season.h"
#include "audio.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <SDL.h>
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir(p, 0777)
#endif
#ifndef O_BINARY
#define O_BINARY 0
#endif

void host_exit(int code)
{
    TRACE("host_exit(%d) called from %p\n", code, __builtin_return_address(0));
    fflush(stdout);
    fflush(stderr);
    _exit(code);
}

#define SET_CF(c, on) do { if (on) R(c, EFL) |= 1; else R(c, EFL) &= ~1u; } while (0)
#define AX(c) (R(c, EAX) & 0xFFFF)
#define AH(c) ((R(c, EAX) >> 8) & 0xFF)
#define AL(c) (R(c, EAX) & 0xFF)
#define SETAX(c, v) (R(c, EAX) = (R(c, EAX) & ~0xFFFFu) | ((v) & 0xFFFF))
#define SETAL(c, v) (R(c, EAX) = (R(c, EAX) & ~0xFFu) | ((v) & 0xFF))
#define SETAH(c, v) (R(c, EAX) = (R(c, EAX) & ~0xFF00u) | (((v) & 0xFF) << 8))

/* ---- interrupt vectors the game installs (timer, keyboard, ...) ---- */
struct vec pm_vec[256];

/* What an unhooked vector returns from "get vector": a stub that just returns from the interrupt. */
__attribute__((naked)) static void old_vector_stub(void)
{
    __asm__ volatile("iret");
}

/* ---- paths ---- */
static const char *root(void)
{
    static const char *r;
    if (!r) { r = getenv("NHL97_ROOT"); if (!r) r = "."; }
    return r;
}

/* Resolve a DOS path below base: drop the drive, turn backslashes into slashes, match each name ignoring case. */
/* DOS ignores the padding spaces the game leaves in names (the Los Angeles arena is "LA " and its rink file "LA .til": DOS opens LA.TIL, and so do
 * New Jersey, San Jose and Tampa Bay, "NJ ", "SJ ", "TB "): drop them before the dot and at the end of a name. */
static void strip_pad(char *s)
{
    char *dot = strrchr(s, '.'), *e;
    if (dot) {
        for (e = dot; e > s && e[-1] == ' '; ) e--;
        memmove(e, dot, strlen(dot) + 1);
    }
    for (e = s + strlen(s); e > s && e[-1] == ' '; ) *--e = 0;
}

static void resolve_in(const char *base, const char *dos, char *out, size_t n)
{
    char tmp[512], cur[1024];
    char *p, *tok, *save;
    size_t i = 0;
    if (dos[0] && dos[1] == ':') dos += 2;
    for (; *dos && i < sizeof tmp - 1; dos++) tmp[i++] = (*dos == '\\') ? '/' : *dos;
    tmp[i] = 0;
    p = tmp;
    while (*p == '/') p++;
    snprintf(cur, sizeof cur, "%s", base);
    for (tok = strtok_r(p, "/", &save); tok; tok = strtok_r(0, "/", &save)) {
        DIR *d;
        struct dirent *e;
        char next[1024];
        int found = 0;
        strip_pad(tok);
        if (!strcmp(tok, ".")) continue;
        if (!strcmp(tok, "..")) { strncat(cur, "/..", sizeof cur - strlen(cur) - 1); continue; }
        d = opendir(cur);
        if (d) {
            while ((e = readdir(d))) if (!strcasecmp(e->d_name, tok)) { snprintf(next, sizeof next, "%s/%s", cur, e->d_name); found = 1; break; }
            closedir(d);
        }
        if (!found) snprintf(next, sizeof next, "%s/%s", cur, tok);
        snprintf(cur, sizeof cur, "%s", next);
    }
    snprintf(out, n, "%s", cur);
}

/* A DOS path as a host path below $NHL97_ROOT. A file that is not there is looked for below $NHL97_CD (the files of the game's CD,
 * which the game reads from the drive named in NHL.CFG), so the installed folder and the CD can stay apart. */
static int host_path(const char *dos, char *out, size_t n)
{
    static const char *cd;
    struct stat st;
    int mapped = port_season_map_dos(dos, out, (int)n);
    if (mapped == 1) return 0;
    if (mapped == -1) { out[0] = 0; return 0; }
    resolve_in(root(), dos, out, n);
    if (!cd) { cd = getenv("NHL97_CD"); if (!cd) cd = ""; }
    if (*cd && stat(out, &st)) {
        char alt[1100];
        resolve_in(cd, dos, alt, sizeof alt);
        if (!stat(alt, &st)) snprintf(out, n, "%s", alt);
    }
    /* Still not there: the game also reads files that DOS found through the PATH or an environment variable (the Gravis patches in
     * C:\ULTRASND\MIDI, named by ULTRADIR) and that sit next to the game folder, not in it. Look in the folder above the game folder,
     * in the folder of the program and above it; the first that has the file wins. A file that is to be created is not affected. */
    if (stat(out, &st)) {
        char base[1100], alt[1100];
        const char *exe = SDL_GetBasePath();
        int k;
        for (k = 0; k < 3; k++) {
            if (k == 0) snprintf(base, sizeof base, "%s/..", root());
            else if (k == 1) snprintf(base, sizeof base, "%s", exe ? exe : ".");
            else snprintf(base, sizeof base, "%s/..", exe ? exe : ".");
            resolve_in(base, dos, alt, sizeof alt);
            if (!stat(alt, &st)) { snprintf(out, n, "%s", alt); TRACE("found %s\n", alt); break; }
        }
    }
    return 0;
}

/* GLOBAL.SET: the settings file SETUP (DOSSETUP.EXE) writes and HOCKEY.EXE reads at start (sub_4B307). The game only checks that it
 * opens and that its first dword is 16059h; otherwise it prints "You must first use the SETUP program..." and stops. Layout: a 130h-byte
 * block (read to 1AC810h; byte 4 = 1AC814h, install mode in bits 0-1), the install path as a C string (1AC948h, at most 20 chars), then
 * 1E7h bytes (1ACB44h: control sets and the eight user logs). When the file is in neither the game folder nor $NHL97_CD, write the
 * values of a real SETUP-written GLOBAL.SET: install mode 3 with the CD at D:\ (the port drops drive letters and finds CD files below
 * $NHL97_CD), and the sound and control settings of a working install. The game rewrites it when options change; the user can replace it with SETUP's. */
static const unsigned char default_global_set[] = {
    0x59,0x60,0x01,0x00,0x93,0x00,0x00,0x00,0x03,0x92,0x93,0xff,0x3f,0x01,0x00,0x00,
    0x00,0x80,0x02,0x00,0x00,0xe0,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x04,
    0x00,0x0a,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x35,0x35,0x35,0x34,0x34,0x34,0x33,
    0x33,0x33,0x33,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x41,0x54,0x20,
    0x26,0x46,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x41,0x54,0x44,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,
    0x00,0x00,0x00,0x44,0x65,0x66,0x61,0x75,0x6c,0x74,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x13,0x00,0x00,0x01,0x38,0x00,
    0x00,0x00,0x39,0x00,0x00,0x00,0x47,0x00,0x00,0x00,0x48,0x00,0x00,0x00,0x49,0x00,
    0x00,0x00,0x4b,0x00,0x00,0x00,0x4d,0x00,0x00,0x00,0x4f,0x00,0x00,0x00,0x50,0x00,
    0x00,0x00,0x51,0x00,0x00,0x00,0x3b,0x00,0x00,0x00,0x3c,0x00,0x00,0x00,0x3d,0x00,
    0x00,0x00,0x3e,0x00,0x00,0x00,0x3f,0x00,0x00,0x00,0x40,0x00,0x00,0x00,0x41,0x00,
    0x00,0x00,0x42,0x00,0x00,0x00,0x43,0x00,0x00,0x00,0x44,0x00,0x00,0x00,0x00,0x00,
    0x44,0x3a,0x5c,0x00,0x00,0x79,0x55,0x91,0x00,0xff,0xff,0x55,0x73,0x65,0x72,0x20,
    0x4c,0x6f,0x67,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x55,0x73,0x65,0x72,
    0x20,0x4c,0x6f,0x67,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x55,0x73,0x65,
    0x72,0x20,0x4c,0x6f,0x67,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x55,0x73,
    0x65,0x72,0x20,0x4c,0x6f,0x67,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0x55,
    0x73,0x65,0x72,0x20,0x4c,0x6f,0x67,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,
    0x55,0x73,0x65,0x72,0x20,0x4c,0x6f,0x67,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,
    0xff,0x55,0x73,0x65,0x72,0x20,0x4c,0x6f,0x67,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0xff,0xff,0x55,0x73,0x65,0x72,0x20,0x4c,0x6f,0x67,0x00,0x00,0x00,0x00,0x00,0x00,
};
#define GLOBAL_SET_SIZE 795

void dos_default_config(void)
{
    static unsigned char b[GLOBAL_SET_SIZE];
    char path[1100];
    struct stat st;
    FILE *f;
    host_path("GLOBAL.SET", path, sizeof path);
    if (!stat(path, &st)) return;
    if (getenv("NHL97_NO_DEFAULT_SET")) return;
    memcpy(b, default_global_set, sizeof default_global_set);
    snprintf(path, sizeof path, "%s/GLOBAL.SET", root());
    f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write default %s\n", path); return; }
    fwrite(b, 1, sizeof b, f);
    fclose(f);
    fprintf(stderr, "wrote default %s\n", path);
}

/* The game saves seasons, playoffs and exhibition stats in folders below its own (SEASON\00001KEY.DB, PLAYOFF\, EXHIBIT\, USER\,
 * HILITES\) that its installer made. A copied game folder may not have them: creating a file there failed (path not found), and the
 * game reported that as "out of disk space" when a season was created. Make the missing folders when a file is created. */
static int make_parents(const char *path)
{
    char dir[1100];
    char *p;
    int made = 0;
    snprintf(dir, sizeof dir, "%s", path);
    for (p = dir + 1; *p; p++) {
        if (*p != '/' && *p != '\\') continue;
        *p = 0;
        if (!MKDIR(dir)) made = 1;
        *p = '/';
    }
    return made;
}

static void dos_error(ctx_t *c, int err)
{
    int code = 1;
    switch (err) {
    case ENOENT: code = 2; break;
    case ENOTDIR: code = 3; break;
    case EMFILE: code = 4; break;
    case EACCES: case EPERM: case EROFS: code = 5; break;
    case EBADF: code = 6; break;
    case ENOMEM: code = 8; break;
    case EEXIST: code = 80; break;
    }
    SETAX(c, code);
    SET_CF(c, 1);
}

/* ---- find first / find next ---- */
struct find { DIR *dir; char pattern[16]; char base[1024]; };
static struct find finds[8];
static uint8_t *dta;

static int wild(const char *pat, const char *name)
{
    for (; *pat; pat++, name++) {
        if (*pat == '*') { while (*pat == '*') pat++; if (!*pat) return 1; while (*name) if (wild(pat, name++)) return 1; return 0; }
        if (*pat != '?' && toupper((unsigned char)*pat) != toupper((unsigned char)*name)) return 0;
        if (!*name) return 0;
    }
    return !*name;
}

/* DTA layout used by DOS: 0x15 attribute, 0x16 time, 0x18 date, 0x1A size, 0x1E name. We keep the search slot at 0x00. */
static int find_next(ctx_t *c, struct find *f)
{
    struct dirent *e;
    while ((e = readdir(f->dir))) {
        char full[1100];
        struct stat st;
        if (!wild(f->pattern, e->d_name)) continue;
        snprintf(full, sizeof full, "%s/%s", f->base, e->d_name);
        if (stat(full, &st)) continue;
        struct tm *t = localtime(&st.st_mtime);
        dta[0x15] = S_ISDIR(st.st_mode) ? 0x10 : 0x20;
        *(uint16_t *)(dta + 0x16) = (t->tm_hour << 11) | (t->tm_min << 5) | (t->tm_sec / 2);
        *(uint16_t *)(dta + 0x18) = ((t->tm_year - 80) << 9) | ((t->tm_mon + 1) << 5) | t->tm_mday;
        *(uint32_t *)(dta + 0x1A) = (uint32_t)st.st_size;
        memset(dta + 0x1E, 0, 13);
        for (int i = 0; i < 12 && e->d_name[i]; i++) dta[0x1E + i] = toupper((unsigned char)e->d_name[i]);
        return 1;
    }
    (void)c;
    return 0;
}


/* ---- DOS memory (below 1 MB) ----
 * DOS/4GW lets a flat program reach conventional memory at its physical address. The host maps 0x10000-0xFFFFF the same way (the
 * VGA window at 0xA0000 is plain memory that the video code presents) and hands out real-mode buffers from LOW_DOS_POOL (above the command line and environment) to 0x9FFFF.
 * Every block gets the same selector (the flat data selector), so a free cannot name its block: it gives back the most recent one.
 * That is how the game uses it: it takes the largest block and the rest, then frees the rest so that the sound driver's DMA
 * buffer fits. */
#define DOS_POOL_LO LOW_DOS_POOL
#define DOS_POOL_HI 0xA0000u
static uint32_t dos_next = DOS_POOL_LO;
static uint32_t dos_blocks[64];         /* start of each block still allocated, in order */
static int dos_nblocks;

int map_low_memory(void)
{
    return plat_map_fixed(0x10000, 0xF0000) ? 0 : -1;
}

/* The EA memory manager grabs the biggest block it can get and then grows it with _nexpand, which makes the Watcom heap add DPMI
 * blocks until an allocation fails. On DOS the machine's memory ran out first; here the blocks are at most 32 MB and 64 MB in all. */
#define DPMI_MAX_BLOCK 0x2000000u
#define DPMI_TOTAL 0x4000000u

static struct { uint32_t addr, size; } dpmi_blocks[512];
static uint32_t dpmi_used;

static void *dpmi_alloc(uint32_t size)
{
    void *m;
    int i;
    if (size > DPMI_MAX_BLOCK || size > DPMI_TOTAL - dpmi_used) return 0;
    for (i = 0; i < 512 && dpmi_blocks[i].addr; i++) ;
    if (i == 512 || !(m = plat_map_any(size))) return 0;
    dpmi_blocks[i].addr = (uint32_t)m;
    dpmi_blocks[i].size = size;
    dpmi_used += size;
    return m;
}

/* the size of a block from dpmi_alloc (the handle is its address), or 0 */
static uint32_t dpmi_size(uint32_t handle)
{
    int i;
    for (i = 0; i < 512; i++) if (dpmi_blocks[i].addr == handle) return dpmi_blocks[i].size;
    return 0;
}

static int dpmi_free(uint32_t handle)
{
    int i;
    for (i = 0; i < 512; i++)
        if (dpmi_blocks[i].addr == handle) {
            plat_unmap((void *)handle, dpmi_blocks[i].size);
            dpmi_used -= dpmi_blocks[i].size;
            dpmi_blocks[i].addr = dpmi_blocks[i].size = 0;
            return 1;
        }
    return 0;
}

#include "overbar/snap.h"
/* what a state of the game holds of this file (online play's rollback, netplay.c): the tables of the memory handed out, the command
 * line, environment and DOS memory below the pool's top, and every DPMI block */
int dos_snap_regions(struct ob_snap_region *r, int n, int max)
{
    int i;
#define ADD(ptr, len) do { if (n >= max) return -1; r[n].p = (void *)(ptr); r[n].n = (len); n++; } while (0)
    ADD(&dos_next, sizeof dos_next);
    ADD(dos_blocks, sizeof dos_blocks);
    ADD(&dos_nblocks, sizeof dos_nblocks);
    ADD(dpmi_blocks, sizeof dpmi_blocks);
    ADD(&dpmi_used, sizeof dpmi_used);
    ADD((uintptr_t)LOW_CMDLINE, dos_next - LOW_CMDLINE);
    for (i = 0; i < 512; i++) if (dpmi_blocks[i].addr) ADD((uintptr_t)dpmi_blocks[i].addr, dpmi_blocks[i].size);
#undef ADD
    return n;
}

/* ---- DPMI (int 31h) ---- */
#define BXCX(c) ((R(c, EBX) << 16) | (R(c, ECX) & 0xFFFF))
#define SETBXCX(c, v) do { R(c, EBX) = (R(c, EBX) & ~0xFFFFu) | ((v) >> 16); R(c, ECX) = (R(c, ECX) & ~0xFFFFu) | ((v) & 0xFFFF); } while (0)
#define SIDI(c) ((R(c, ESI) << 16) | (R(c, EDI) & 0xFFFF))
#define SETSIDI(c, v) do { R(c, ESI) = (R(c, ESI) & ~0xFFFFu) | ((v) >> 16); R(c, EDI) = (R(c, EDI) & ~0xFFFFu) | ((v) & 0xFFFF); } while (0)

/* int 2Fh: MSCDEX, so NHL 97's "run from the CD" check passes. One CD drive, D:, version 2.10. Device requests (1510h) are
 * answered "done" with nothing transferred: the game's files come from NHL97_ROOT, and CD audio is not played. */
static int mscdex_int2f(ctx_t *c)
{
    uint32_t bx = R(c, EBX);
    switch (AX(c)) {
    case 0x1500: R(c, EBX) = (R(c, EBX) & ~0xFFFFu) | 1; R(c, ECX) = (R(c, ECX) & ~0xFFFFu) | 3; return 1;   /* 1 drive, first is D: */
    case 0x1501: if (bx >= 0x1000) memset((void *)(uintptr_t)bx, 0, 5); return 1;                          /* drive device list */
    case 0x150B: SETAX(c, (R(c, ECX) & 0xFFFF) == 3 ? 1 : 0); R(c, EBX) = (R(c, EBX) & ~0xFFFFu) | 0xADAD; return 1;
    case 0x150C: R(c, EBX) = (R(c, EBX) & ~0xFFFFu) | 0x020A; return 1;                                      /* version 2.10 */
    case 0x150D: if (bx >= 0x1000) *(uint8_t *)(uintptr_t)bx = 3; return 1;                                   /* drive letters: D: */
    case 0x1510: if (bx >= 0x1000) { uint16_t st = 0x0100; memcpy((uint8_t *)(uintptr_t)bx + 3, &st, 2); } return 1;
    }
    TRACE("int 2Fh ax=%04x: no multiplex service\n", (unsigned)AX(c));
    SETAL(c, 0); return 1;
}

static int int31(ctx_t *c)
{
    switch (AX(c)) {
    case 0x0006:                                    /* segment base address: flat */
        R(c, ECX) = (R(c, ECX) & ~0xFFFFu); R(c, EDX) = (R(c, EDX) & ~0xFFFFu); SET_CF(c, 0); return 1;
    case 0x0100: {                                  /* allocate DOS memory: BX paragraphs -> AX segment, DX selector */
        uint32_t bytes = (R(c, EBX) & 0xFFFF) * 16;
        if (dos_next + bytes > DOS_POOL_HI || dos_nblocks == 64) {
            SETAX(c, 8); R(c, EBX) = (R(c, EBX) & ~0xFFFFu) | (DOS_POOL_HI - dos_next) / 16; SET_CF(c, 1); return 1;
        }
        TRACE("DOS memory %05x, %u bytes\n", (unsigned)dos_next, (unsigned)bytes);
        SETAX(c, dos_next >> 4);
        { uint16_t ds; __asm__ volatile("mov %%ds, %0" : "=r"(ds)); R(c, EDX) = (R(c, EDX) & ~0xFFFFu) | ds; }
        dos_blocks[dos_nblocks++] = dos_next;
        dos_next += (bytes + 15) & ~15u;
        SET_CF(c, 0); return 1;
    }
    case 0x0101:                                    /* free DOS memory: the most recent block */
        if (dos_nblocks) dos_next = dos_blocks[--dos_nblocks];
        TRACE("DOS memory free -> next %05x\n", (unsigned)dos_next);
        SET_CF(c, 0); return 1;
    case 0x0200: R(c, ECX) = (R(c, ECX) & ~0xFFFFu); R(c, EDX) = (R(c, EDX) & ~0xFFFFu); SET_CF(c, 0); return 1;
    case 0x0201: SET_CF(c, 0); return 1;
    case 0x0204: R(c, ECX) = (R(c, ECX) & ~0xFFFFu) | (R(c, CS) & 0xFFFF); R(c, EDX) = pm_vec[R(c, EBX) & 0xFF].off ? pm_vec[R(c, EBX) & 0xFF].off : (uint32_t)old_vector_stub; SET_CF(c, 0); return 1;
    case 0x0205: pm_vec[R(c, EBX) & 0xFF].off = R(c, EDX); pm_vec[R(c, EBX) & 0xFF].sel = R(c, ECX) & 0xFFFF; SET_CF(c, 0);
        TRACE("pm vector %02x -> %04x:%08x\n", (unsigned)(R(c, EBX) & 0xFF), (unsigned)(R(c, ECX) & 0xFFFF), (unsigned)R(c, EDX)); return 1;
    case 0x0400: SETAX(c, 0x005A); R(c, EBX) = 3; R(c, ECX) = (R(c, ECX) & ~0xFF) | 4; R(c, EDX) = 0x0870; SET_CF(c, 0); return 1;
    case 0x0500: {                                  /* free memory information */
        uint32_t *info = (uint32_t *)R(c, EDI);
        memset(info, 0xFF, 48);
        info[0] = DPMI_TOTAL - dpmi_used < DPMI_MAX_BLOCK ? DPMI_TOTAL - dpmi_used : DPMI_MAX_BLOCK;
        info[1] = info[2] = info[4] = info[5] = (DPMI_TOTAL - dpmi_used) >> 12; info[3] = DPMI_TOTAL >> 12;
        SET_CF(c, 0); return 1;
    }
    case 0x0501: {                                  /* allocate linear memory block */
        uint32_t size = BXCX(c);
        void *m = dpmi_alloc(size);
        TRACE("alloc %u -> %p\n", size, m);
        if (!m) { SETAX(c, 0x8013); SET_CF(c, 1); return 1; }
        SETBXCX(c, (uint32_t)m);
        SETSIDI(c, (uint32_t)m);                    /* the handle is the address */
        SET_CF(c, 0); return 1;
    }
    case 0x0502:                                    /* free linear memory block */
        TRACE("free %08x\n", (unsigned)SIDI(c));
        if (!dpmi_free(SIDI(c))) { SETAX(c, 0x8023); SET_CF(c, 1); return 1; }
        SET_CF(c, 0); return 1;
    case 0x0503: {                                  /* resize: a fresh block, old contents copied */
        uint32_t old = SIDI(c), size = BXCX(c), old_size = dpmi_size(old);
        void *m = dpmi_alloc(size);
        if (!m) { SETAX(c, 0x8013); SET_CF(c, 1); return 1; }
        memcpy(m, (void *)old, old_size < size ? old_size : size);
        dpmi_free(old);
        SETBXCX(c, (uint32_t)m); SETSIDI(c, (uint32_t)m); SET_CF(c, 0); return 1;
    }
    case 0x0800: {                                  /* map physical memory: identity below 1 MB, a private block above */
        uint32_t phys = BXCX(c), size = SIDI(c);
        if (phys + size <= 0x100000) { SETBXCX(c, phys); }
        else {
            void *m = dpmi_alloc(size);
            if (!m) { SETAX(c, 0x8021); SET_CF(c, 1); return 1; }
            SETBXCX(c, (uint32_t)m);
        }
        SET_CF(c, 0); return 1;
    }
    case 0x0300: case 0x0302: {                     /* simulate a real-mode interrupt: the registers are in a DPMI call structure at ES:EDI */
        uint8_t *rm = (uint8_t *)R(c, EDI);
        ctx_t t = *c;
        uint32_t v;
        int vec = R(c, EBX) & 0xFF, ok;
        uint16_t es, fl;
        memcpy(&es, rm + 0x22, 2);
        memcpy(&v, rm + 0x00, 4); R(&t, EDI) = ((uint32_t)es << 4) + (v & 0xFFFF);   /* ES:DI as a flat address */
        memcpy(&v, rm + 0x04, 4); R(&t, ESI) = v;
        memcpy(&v, rm + 0x08, 4); R(&t, EBP) = v;
        memcpy(&v, rm + 0x10, 4); R(&t, EBX) = v;
        memcpy(&v, rm + 0x14, 4); R(&t, EDX) = v;
        memcpy(&v, rm + 0x18, 4); R(&t, ECX) = v;
        memcpy(&v, rm + 0x1C, 4); R(&t, EAX) = v;
        {   /* pointer arguments: DS:DX for the int 21h file calls, ES:BX for MSCDEX, made flat like ES:DI */
            uint16_t ds; unsigned ah = (R(&t, EAX) >> 8) & 0xFF;
            memcpy(&ds, rm + 0x24, 2);
            if (vec == 0x21 && ds && strchr("\x09\x1A\x39\x3A\x3B\x3C\x3D\x3F\x40\x41\x43\x4E\x56\x5B", (int)ah) && ah)
                R(&t, EDX) = ((uint32_t)ds << 4) + (R(&t, EDX) & 0xFFFF);
            if (vec == 0x10 && ah == 0x10) R(&t, EDX) = ((uint32_t)es << 4) + (R(&t, EDX) & 0xFFFF);   /* DAC block at ES:DX */
            if (vec == 0x2F && ah == 0x15) R(&t, EBX) = ((uint32_t)es << 4) + (R(&t, EBX) & 0xFFFF);
        }
        TRACE("real-mode int %02xh ax=%04x es:di=%08x\n", vec, (unsigned)(R(&t, EAX) & 0xFFFF), (unsigned)R(&t, EDI));
        if (AX(c) == 0x0300 && vec == 0x21 && (R(&t, EAX) & 0xFF00) == 0x6300) {
            /* NHL 97's C library start-up (Watcom __init_mbcs): get the DBCS lead-byte table. An empty table (two zero bytes) at
             * DBCS_TABLE: no double-byte characters. */
            uint16_t ds = DBCS_TABLE >> 4;
            memset((void *)(uintptr_t)DBCS_TABLE, 0, 4);
            memcpy(rm + 0x24, &ds, 2);
            R(&t, ESI) = 0; R(&t, EAX) &= ~0xFFu; R(&t, EFL) &= ~1u;
            ok = 1;
        } else ok = AX(c) == 0x0300 ? dos_int(&t, vec) : 0;
        if (!ok) { static int n; if (n++ < 50) fprintf(stderr, "DPMI 0300: real-mode int %02xh ax=%04x not handled\n", vec, (unsigned)(R(&t, EAX) & 0xFFFF)); SETAX(c, 0x8001); SET_CF(c, 1); return 1; }
        if (vec == 0x10 && ((R(&t, EAX) >> 8) & 0xFF) == 0x10) { uint32_t dx = R(&t, EDX) & 0xFFFF; R(&t, EDX) = (R(&t, EDX) & ~0xFFFFu) | dx; }
        if (vec == 0x2F && ((R(&t, EAX) >> 8) & 0xFF) == 0x15) { uint32_t bx = R(&t, EBX) & 0xFFFF; R(&t, EBX) = bx; }   /* back to the offset */
        v = R(&t, ESI); memcpy(rm + 0x04, &v, 4);
        v = R(&t, EBP); memcpy(rm + 0x08, &v, 4);
        v = R(&t, EBX); memcpy(rm + 0x10, &v, 4);
        v = R(&t, EDX); memcpy(rm + 0x14, &v, 4);
        v = R(&t, ECX); memcpy(rm + 0x18, &v, 4);
        v = R(&t, EAX); memcpy(rm + 0x1C, &v, 4);
        fl = (uint16_t)R(&t, EFL); memcpy(rm + 0x20, &fl, 2);
        SET_CF(c, 0); return 1;
    }
    case 0x0600: case 0x0601: case 0x0602: case 0x0603: case 0x0702: case 0x0703:
        SET_CF(c, 0); return 1;                     /* lock / unlock memory, mark pageable: nothing is ever paged out here (NHL 97 locks its interrupt code) */
    case 0x0900: SETAL(c, 1); SET_CF(c, 0); return 1;   /* disable virtual interrupts: they were enabled */
    case 0x0901: SETAL(c, 1); SET_CF(c, 0); return 1;
    case 0x0902: SETAL(c, 1); SET_CF(c, 0); return 1;
    }
    return 0;
}

/* The BIOS keyboard (int 16h). The game reads it while its own keyboard handler is off: EditText (every name entry: seasons,
 * users, created players, passwords) calls RemoveKeyboardHandler, and BiosKeyFunc is then BiosKeyCall (int 16h). The keys the
 * host sends while no game handler is on IRQ 1 are kept here as BIOS words (scan code << 8 | character). A queue of one writer
 * (the main thread, input.c key_xt) and one reader (the game thread). */
static uint16_t bk_q[32];
static volatile unsigned bk_head, bk_tail;
static volatile int bk_shift;
void dos_bios_key(int xt, int down)
{
    static const char lo[0x3A] = "\0\x1b" "1234567890-=" "\b\t" "qwertyuiop[]" "\r\0" "asdfghjkl;'`" "\0\\" "zxcvbnm,./" "\0*\0 ";
    static const char hi[0x3A] = "\0\x1b" "!@#$%^&*()_+" "\b\t" "QWERTYUIOP{}" "\r\0" "ASDFGHJKL:\"~" "\0|" "ZXCVBNM<>?" "\0*\0 ";
    int sc = xt & 0x7F, ext = xt & 0x100;
    if (!ext && (sc == 0x2A || sc == 0x36)) { bk_shift = down ? bk_shift | (sc == 0x2A ? 2 : 1) : bk_shift & ~(sc == 0x2A ? 2 : 1); return; }
    if (!down || (pm_vec[9].off && pm_vec[9].off != (uint32_t)(uintptr_t)old_vector_stub)) return;   /* (the game's own handler has the keys) */
    int ch = !ext && sc < 0x3A ? (bk_shift ? hi : lo)[sc] : 0;
    if (ext && sc == 0x1C) ch = '\r';
    if (bk_head - bk_tail >= 32) return;
    bk_q[bk_head % 32] = (uint16_t)(sc << 8 | (ch & 0xFF));
    bk_head++;
}
static int int16(ctx_t *c)
{
    int ah = (R(c, EAX) >> 8) & 0xFF, any = bk_head != bk_tail;
    if (ah == 0x00 || ah == 0x10) { R(c, EAX) &= ~0xFFFFu; if (any) { R(c, EAX) |= bk_q[bk_tail % 32]; bk_tail++; } }
    else if (ah == 0x01 || ah == 0x11) {
        R(c, EAX) &= ~0xFFFFu;
        if (any) { R(c, EAX) |= bk_q[bk_tail % 32]; R(c, EFL) &= ~0x40u; } else R(c, EFL) |= 0x40u;   /* ZF: no key waiting */
    }
    else if (ah == 0x02 || ah == 0x12) R(c, EAX) = (R(c, EAX) & ~0xFFu) | (bk_shift & 3);
    else R(c, EAX) &= ~0xFFFFu;
    return 1;
}

static int int21(ctx_t *c)
{
    char path[1100];
    switch (AH(c)) {
    case 0x02: putchar(R(c, EDX) & 0xFF); return 1;
    case 0x09: { char *s = (char *)R(c, EDX); while (*s != '$') putchar(*s++); return 1; }
    case 0x0E: SETAL(c, 5); return 1;
    case 0x68: SET_CF(c, 0); return 1;                         /* commit file: the host's writes go straight to the file */
    case 0xF3: return 1;                                       /* NHL 97's FPU start-up asks DOS/4GW (F3h): nothing to do here */
    case 0x19: SETAL(c, 2); return 1;                          /* current drive C: */
    case 0x1A: dta = (uint8_t *)R(c, EDX); return 1;
    case 0x25: pm_vec[AL(c)].off = R(c, EDX); pm_vec[AL(c)].sel = 0; TRACE("setvect %02x -> %08x\n", AL(c), (unsigned)R(c, EDX)); return 1;
    case 0x35: R(c, EBX) = pm_vec[AL(c)].off ? pm_vec[AL(c)].off : (uint32_t)old_vector_stub; R(c, ES) = R(c, CS); return 1;
    case 0x2A: {
        time_t t = time(0); struct tm *tm = localtime(&t);
        R(c, ECX) = tm->tm_year + 1900; R(c, EDX) = ((tm->tm_mon + 1) << 8) | tm->tm_mday; SETAL(c, tm->tm_wday); return 1;
    }
    case 0x2C: {
        time_t now_t = time(0); unsigned ms = SDL_GetTicks() % 1000; struct tm *tm = localtime(&now_t);
        R(c, ECX) = (tm->tm_hour << 8) | tm->tm_min; R(c, EDX) = (tm->tm_sec << 8) | (ms / 10); return 1;
    }
    case 0x30: SETAX(c, 0x0005); R(c, EBX) = 0; R(c, ECX) = 0; return 1;      /* DOS 5.0 */
    case 0x36: {                                                /* free disk space: 64 x 512-byte sectors per cluster */
        unsigned tc, fc, spc, bps;
        int letter = (R(c, EDX) & 0xFF) ? 'A' + (int)(R(c, EDX) & 0xFF) - 1 : 'A';
        if (port_season_diskfree(letter, &tc, &fc, &spc, &bps) == 0) {
            SETAX(c, spc); R(c, EBX) = fc; R(c, ECX) = bps; R(c, EDX) = tc; SET_CF(c, 0); return 1;
        }
        SETAX(c, 64); R(c, EBX) = 0xFFFF; R(c, ECX) = 512; R(c, EDX) = 0xFFFF; SET_CF(c, 0); return 1;   /* 2 GB free (the most FAT16 can say) */
    }
    case 0x39: host_path((char *)R(c, EDX), path, sizeof path); if (MKDIR(path)) dos_error(c, errno); else SET_CF(c, 0); return 1;
    case 0x3A: host_path((char *)R(c, EDX), path, sizeof path); if (rmdir(path)) dos_error(c, errno); else SET_CF(c, 0); return 1;
    case 0x3B: SET_CF(c, 0); return 1;
    case 0x3C: case 0x3D: {
        int flags, fd;
        host_path((char *)R(c, EDX), path, sizeof path);
        if (AH(c) == 0x3C) flags = O_RDWR | O_CREAT | O_TRUNC;
        else flags = (AL(c) & 3) == 0 ? O_RDONLY : (AL(c) & 3) == 1 ? O_WRONLY : O_RDWR;
        fd = open(path, flags | O_BINARY, 0666);
        if (fd < 0 && errno == ENOENT && (flags & O_CREAT) && make_parents(path)) fd = open(path, flags | O_BINARY, 0666);
        TRACE("open %s -> %d\n", path, fd);
        if (getenv("NHL97_VLOG")) { static int n; if (n++ < 200) fprintf(stderr, "dos: %u open%s \"%s\" -> %d\n", *(volatile uint32_t *)GAME_ADDR(ORIG_TICKCOUNT), AH(c) == 0x3C ? " (create)" : "", path, fd); }
        if (fd < 0) { static int n; if (n++ < 100) fprintf(stderr, "dos: open \"%s\" (%s) failed\n", (char *)R(c, EDX), path); }
        if (strstr(path, ".SET") || strstr(path, ".set")) alog("open %s -> %d", path, fd);
        {                                               /* nhl97-audio.log: the music, instrument and sound files the game uses */
            const char *dot = strrchr(path, '.');
            static int n_open_logged;
            if (dot && n_open_logged < 300 && (!strcasecmp(dot, ".KMS") || !strcasecmp(dot, ".CFG") || !strcasecmp(dot, ".PAT") ||
                !strcasecmp(dot, ".SCN") || !strcasecmp(dot, ".TIM") || !strcasecmp(dot, ".DIG") || !strcasecmp(dot, ".PPV") ||
                !strcasecmp(dot, ".IFF") || !strcasecmp(dot, ".MID") || !strcasecmp(dot, ".INI"))) {
                n_open_logged++;
                audio_log("open %s (%s)", path, fd < 0 ? "not found" : "ok");
            }
        }
        if (fd < 0) dos_error(c, errno); else { R(c, EAX) = (uint32_t)fd; SET_CF(c, 0); }   /* DOS/4GW returns the handle zero-extended in EAX */
        return 1;
    }
    case 0x3E: if (R(c, EBX) > 2) close(R(c, EBX)); SET_CF(c, 0); return 1;
    case 0x3F: {
        ssize_t n = read(R(c, EBX), (void *)R(c, EDX), R(c, ECX));
        if (n < 0) dos_error(c, errno); else { SETAX(c, n); R(c, EAX) = n; SET_CF(c, 0); }
        return 1;
    }
    case 0x40: {
        ssize_t n = write(R(c, EBX), (void *)R(c, EDX), R(c, ECX));
        if (n < 0) dos_error(c, errno); else { R(c, EAX) = n; SET_CF(c, 0); }
        return 1;
    }
    case 0x41: host_path((char *)R(c, EDX), path, sizeof path); if (unlink(path)) dos_error(c, errno); else SET_CF(c, 0); return 1;
    case 0x47:                                                 /* current directory: the root (DOS paths resolve below the game folder) */
        *(char *)R(c, ESI) = 0; SET_CF(c, 0); return 1;
    case 0x43: {                                               /* get/set file attributes */
        struct stat st;
        host_path((char *)R(c, EDX), path, sizeof path);
        TRACE("attrib %s al=%02x\n", path, AL(c));
        if (stat(path, &st)) { dos_error(c, errno); return 1; }
        if (AL(c) == 0) {
            R(c, ECX) = S_ISDIR(st.st_mode) ? 0x10 : 0x20;
            SET_CF(c, 0);
        } else SET_CF(c, 0);
        return 1;
    }
    case 0x42: {
        off_t o = lseek(R(c, EBX), (int32_t)((R(c, ECX) << 16) | (R(c, EDX) & 0xFFFF)), AL(c));
        if (o < 0) dos_error(c, errno); else { SETAX(c, o); R(c, EDX) = (uint32_t)o >> 16; R(c, EAX) = (uint32_t)o & 0xFFFF; SET_CF(c, 0); }
        return 1;
    }
    case 0x44:                                                 /* IOCTL: device info for the C library */
        if (AL(c) == 0) { R(c, EDX) = R(c, EBX) <= 2 ? 0x80D3 : 0x0002; SET_CF(c, 0); return 1; }
        if (AL(c) == 0x0D) { SETAX(c, 1); SET_CF(c, 1); return 1; }   /* generic block-device request: not supported */
        break;
    case 0x48: SETAX(c, 8); R(c, EBX) = 0; SET_CF(c, 1); return 1;         /* allocate memory: none (the heap uses DPMI blocks) */
    case 0x49: case 0x4A: SET_CF(c, 0); return 1;
    case 0x4C: TRACE("exit %d\n", AL(c)); host_exit(AL(c)); return 1;
    case 0x4E: {
        const char *spec = (const char *)R(c, EDX), *name;
        char dir[512], *s;
        struct find *f = &finds[0];
        host_path(spec, path, sizeof path);
        s = strrchr(path, '/');
        if (!s) s = path - 1;
        name = s + 1;
        snprintf(f->pattern, sizeof f->pattern, "%s", name);
        snprintf(dir, sizeof dir, "%.*s", (int)(s - path) > 0 ? (int)(s - path) : 1, s > path ? path : ".");
        snprintf(f->base, sizeof f->base, "%s", dir);
        if (f->dir) closedir(f->dir);
        f->dir = opendir(dir);
        if (!f->dir || !dta || !find_next(c, f)) { SETAX(c, 18); SET_CF(c, 1); } else SET_CF(c, 0);
        return 1;
    }
    case 0x4F:
        if (!finds[0].dir || !find_next(c, &finds[0])) { SETAX(c, 18); SET_CF(c, 1); } else SET_CF(c, 0);
        return 1;
    case 0x5B: host_path((char *)R(c, EDX), path, sizeof path);               /* create new file */
        { int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_BINARY, 0666);
          if (fd < 0 && errno == ENOENT && make_parents(path)) fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_BINARY, 0666);
          if (fd < 0) dos_error(c, errno); else { R(c, EAX) = fd; SET_CF(c, 0); } }
        return 1;
    }
    return 0;
}

/* Print the words on the stack that point into the game's code: the likely callers of the routine that trapped. */
static void backtrace_hint(ctx_t *c)
{
    uint32_t *sp = (uint32_t *)R(c, ESP);
    int i, n = 0;
    fprintf(stderr, "stack callers:");
    for (i = 0; i < 64 && n < 10; i++)
        if (IN_GAME_CODE(sp[i])) { fprintf(stderr, " %08x", sp[i]); n++; }
    fprintf(stderr, "\n");
}

int dos_int(ctx_t *c, int vec)
{
    int ok = 0;
    if (stats_on) stats_int(vec, (R(c, EAX) >> 8) & 0xFF);
    TRACE("int %02xh ax=%04x bx=%08x cx=%08x dx=%08x eip=%08x\n", vec, (unsigned)AX(c), (unsigned)R(c, EBX),
          (unsigned)R(c, ECX), (unsigned)R(c, EDX), (unsigned)R(c, EIP));
    if (vec == 0x21) {
        /* A DOS call that takes long (a file open scanned by a virus checker, a big read) cannot be interrupted here, and the sound
         * interrupt that is due meanwhile is late (the music then repeats a piece): it is noted in nhl97-audio.log. */
        static int logged;
        int ah = (R(c, EAX) >> 8) & 0xFF;
        int64_t t0 = plat_now_ns(), took;
        ok = int21(c);
        took = plat_now_ns() - t0;
        if (took > 3000000LL && logged < 60) {
            logged++;
            audio_log("slow DOS call: int 21h ah=%02x (%s) took %.1f ms", ah, ah == 0x3D ? "open" : ah == 0x3F ? "read" : ah == 0x42 ? "seek" : ah == 0x3E ? "close" :
                      ah == 0x4E || ah == 0x4F ? "find file" : ah == 0x2C ? "time" : "other", took / 1e6);
        }
    }
    else if (vec == 0x31) ok = int31(c);
    else if (vec == 0x10) ok = video_int10(c);
    else if (vec == 0x33) ok = input_mouse(c);
    else if (vec == 0x16) ok = int16(c);
    else if (vec == 0x2F) ok = mscdex_int2f(c);
    if (!ok) backtrace_hint(c);
    if (!ok) fprintf(stderr, "unhandled int %02xh ax=%04x bx=%08x cx=%08x dx=%08x\n", vec, (unsigned)AX(c), (unsigned)R(c, EBX), (unsigned)R(c, ECX), (unsigned)R(c, EDX));
    return ok;
}
