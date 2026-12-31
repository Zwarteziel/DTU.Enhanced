/* Undermountain Enhanced - DOS services (int 21h, int 2Fh) on top of the host file system */
#define _GNU_SOURCE
#include "dtu.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <sys/stat.h>
#include "platform.h"
#include "iso9660.h"
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#define localtime_r(t, tm) localtime_s(tm, t)
#define ftruncate _chsize
#define mkdir(p, m) _mkdir(p)
#define OPEN_FLAGS O_BINARY
#else
#define OPEN_FLAGS 0
#endif

#define MAXH 64
#define H_FREE (-1)
#define H_IMG (-2)
static int htab[MAXH];             /* DOS handle -> host fd (H_FREE; H_IMG = a file of the CD image) */
static char hname[MAXH][64];
static int himg[MAXH];             /* CD image: the entry of the file and the position in it */
static uint32_t hpos[MAXH];
#define BAD_HANDLE(h) ((h) >= MAXH || htab[h] == H_FREE)

/* The CD as an image file (.iso, .cue with .bin, GOG's .gog with .bdn or
   .ins): dtu_cd_dir names the image instead of a folder. The CD drive is then
   served from it, read-only. */
static Iso cd_iso;
static int cd_img;
int dos_is_cd_image(const char *path)
{
    const char *e = strrchr(path, '.');
    static const char *const ext[] = { ".iso", ".cue", ".bin", ".img", ".gog", ".bdn", ".ins" };
    if (!e || strchr(e, '/') || strchr(e, '\\')) return 0;
    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++) if (!strcasecmp(e, ext[i])) return 1;
    return 0;
}
/* 1 if the image holds the CD of the game (DTU\DTU.INI or DTU\HMC.COW) */
int dos_cd_image_ok(const char *path)
{
    Iso t;
    if (iso_open(&t, path)) return 0;
    int ok = iso_find(&t, "DTU\\DTU.INI") >= 0 || iso_find(&t, "DTU\\HMC.COW") >= 0;
    iso_close(&t);
    return ok;
}
static int cur_drive = 2;          /* C: */
static char cwd[26][128];          /* per drive, DOS style without drive, e.g. "\" */
static uint32_t dta_addr;
static int cd_letter = 3;          /* D: */

/* findfirst state, kept per DTA (img: a folder of the CD image, its entry
   or -2 for the root, and the next entry to look at) */
typedef struct { uint32_t dta; char dir[1024]; char pat[16]; int attr; DIR *d; int img, idir, inext; } find_state;
static find_state fs[8];

static int find_ci(const char *dir, const char *name, char *out, size_t outlen);

/* The time of day the game sees (int 21h 2Ah, 2Ch): the time of the PC when the
   program started, then the program's own monotonic clock (plat_now, the clock of
   the timer interrupts too). DTU_CLOCK=seconds since 1970 sets the start (tests). */
static double clock_base;
double dos_clock_now(void) { return clock_base + plat_now(); }

void dos_init(void)
{
    {
        const char *e = getenv("DTU_CLOCK");
        clock_base = (e ? atof(e) : (double)time(NULL)) - plat_now();
    }
    for (int i = 0; i < MAXH; i++) htab[i] = H_FREE;
    htab[0] = 0; htab[1] = 1; htab[2] = 2; htab[3] = H_FREE; htab[4] = H_FREE;
    if (dtu_cd_dir[0] && dos_is_cd_image(dtu_cd_dir)) {
        if (iso_open(&cd_iso, dtu_cd_dir) == 0) {
            cd_img = 1;
            dtu_log("[dos] the CD is the image %s (\"%s\", %d files and folders, %u bytes per sector)", dtu_cd_dir, cd_iso.label, cd_iso.n, cd_iso.sector);
        } else dtu_log("[dos] cannot read the CD image %s", dtu_cd_dir);
    }
    strcpy(hname[0], "stdin"); strcpy(hname[1], "stdout"); strcpy(hname[2], "stderr");
    for (int i = 0; i < 26; i++) strcpy(cwd[i], "\\");
    dta_addr = (PSP_SEG << 4) + 0x80;
    /* The game keeps its saved games in the folder SAVE, which its installer
       makes; it does not make it itself ("Error loading temp level data" when
       saving). A game folder copied by hand may lack it. */
    {
        char sp[1200], nm[64];
        if (!find_ci(dtu_game_dir, "SAVE", nm, sizeof nm)) {
            snprintf(sp, sizeof sp, "%s/SAVE", dtu_game_dir);
            dtu_log("[dos] no folder SAVE in the game folder: %s", mkdir(sp, 0755) == 0 ? "made it" : "cannot make it");
        }
    }
    /* The game opens its CD files through the path in DTU.CFG ("CDPath=D:\DTU"),
       the drive its installer saw. The CD is offered under that letter. */
    char cfgpath[1200], line[256];
    snprintf(cfgpath, sizeof cfgpath, "%s/DTU.CFG", dtu_game_dir);
    FILE *f = fopen(cfgpath, "rb");
    if (f) {
        while (fgets(line, sizeof line, f))
            if (!strncasecmp(line, "CDPath=", 7) && line[8] == ':') {
                int l = toupper((unsigned char)line[7]) - 'A';
                if (l >= 3 && l < 26) cd_letter = l;
                dtu_log("[dos] DTU.CFG: CDPath=%.*s -> the CD is drive %c:", (int)strcspn(line + 7, "\r\n"), line + 7, 'A' + cd_letter);
                break;
            }
        fclose(f);
    }
}

static int dos_err(dtu_regs *r, int code)
{
    EAX = (EAX & 0xffff0000u) | (uint16_t)code;
    SET_CF();
    return 0;
}

static int errno_to_dos(int e)
{
    switch (e) {
    case ENOENT: return 2;
    case ENOTDIR: return 3;
    case EMFILE: return 4;
    case EACCES: case EPERM: case EROFS: return 5;
    case EEXIST: return 0x50;
    default: return 0x1F;
    }
}

/* case-insensitive lookup of one name inside a host directory */
static int find_ci(const char *dir, const char *name, char *out, size_t outlen)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    if (!d) return 0;
    while ((de = readdir(d))) {
        if (!strcasecmp(de->d_name, name)) {
            snprintf(out, outlen, "%s", de->d_name);
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

/* DOS path -> host path. Drive C: is the game directory, the cd drive is the
   cd directory. must_exist=0 allows a missing last component (create). */
int dos_host_path(const char *dospath, char *out, size_t outlen, int must_exist)
{
    char full[260], comp[260], name[260];
    int drive = cur_drive;
    const char *p = dospath;
    const char *root;

    if (p[0] && p[1] == ':') { drive = toupper((unsigned char)p[0]) - 'A'; p += 2; }
    if (*p == '\\' || *p == '/') snprintf(full, sizeof full, "%s", p);
    else snprintf(full, sizeof full, "%s%s%s", cwd[drive], strcmp(cwd[drive], "\\") ? "\\" : "", p);

    if (drive == cd_letter && dtu_cd_dir[0]) root = dtu_cd_dir;
    else if (drive == 2) root = dtu_game_dir;
    else return 0;

    snprintf(out, outlen, "%s", root);
    {
        char *s = full;
        while (*s) {
            size_t n = 0;
            while (*s == '\\' || *s == '/') s++;
            if (!*s) break;
            while (*s && *s != '\\' && *s != '/' && n < sizeof comp - 1) comp[n++] = *s++;
            comp[n] = 0;
            if (!strcmp(comp, ".")) continue;
            if (!strcmp(comp, "..")) { char *q = strrchr(out, '/'); if (q && q > out + strlen(root) - 1) *q = 0; continue; }
            /* "C:\DTU\..." : the game names its own install dir C:\DTU (the program
               path it is given); the root already is it, also when the game folder
               happens to contain a folder DTU (a copy of the CD, say) */
            if (drive == 2 && !strcasecmp(comp, "DTU") && strlen(out) == strlen(root)) continue;
            if (find_ci(out, comp, name, sizeof name)) {
                size_t l = strlen(out);
                snprintf(out + l, outlen - l, "/%s", name);
            } else {
                int last = (*s == 0) || (s[strspn(s, "\\/")] == 0);
                if (must_exist || !last) {
                    /* the CD may also be given as its folder DTU itself (a copy of it) */
                    if (drive == cd_letter && !strcasecmp(comp, "DTU") && strlen(out) == strlen(root)) continue;
                    return 0;
                }
                size_t l = strlen(out);
                for (char *c = comp; *c; c++) *c = toupper((unsigned char)*c);
                snprintf(out + l, outlen - l, "/%s", comp);
            }
        }
    }
    return 1;
}

/* DOS path on the CD drive of an image -> its entry (-2 = the root, -1 = not
   there); -3 if the path is not on the CD drive or there is no image. As with
   a folder, D:\\DTU may also be the root (an image of the folder DTU itself). */
static int cd_image_entry(const char *dospath)
{
    char full[260], out[200] = "";
    int drive = cur_drive;
    const char *p = dospath;
    if (p[0] && p[1] == ':') { drive = toupper((unsigned char)p[0]) - 'A'; p += 2; }
    if (!cd_img || drive != cd_letter) return -3;
    if (*p == '\\' || *p == '/') snprintf(full, sizeof full, "%s", p);
    else snprintf(full, sizeof full, "%s%s%s", cwd[drive], strcmp(cwd[drive], "\\") ? "\\" : "", p);
    for (char *s = full; *s; ) {
        char comp[64]; size_t n = 0;
        while (*s == '\\' || *s == '/') s++;
        if (!*s) break;
        while (*s && *s != '\\' && *s != '/' && n < sizeof comp - 1) comp[n++] = *s++;
        comp[n] = 0;
        if (!strcmp(comp, ".")) continue;
        if (!strcmp(comp, "..")) { char *q = strrchr(out, '\\'); if (q) *q = 0; else out[0] = 0; continue; }
        size_t l = strlen(out);
        if (l + n + 2 >= sizeof out) return -1;
        snprintf(out + l, sizeof out - l, "%s%s", l ? "\\" : "", comp);
    }
    if (!out[0]) return -2;
    int e = iso_find(&cd_iso, out);
    if (e < 0 && !strncasecmp(out, "DTU", 3) && (out[3] == 0 || out[3] == '\\') && iso_find(&cd_iso, "DTU") < 0)
        e = out[3] ? iso_find(&cd_iso, out + 4) : -2;
    return e;
}

static void iso_dos_time(const uint8_t *d, uint16_t *dtime, uint16_t *ddate)
{
    int y = d[0] + 1900;
    *dtime = (uint16_t)((d[3] << 11) | (d[4] << 5) | (d[5] / 2));
    *ddate = (uint16_t)(((y < 1980 ? 0 : y - 1980) << 9) | (d[1] << 5) | d[2]);
}

/* for the host side (the movies): read a file of the CD image */
int dos_cd_image_file(const char *dospath)
{
    int e = cd_image_entry(dospath);
    return e >= 0 && !cd_iso.e[e].isdir ? e : -1;
}
uint32_t dos_cd_image_read(int entry, uint32_t pos, void *buf, uint32_t n) { return iso_read(&cd_iso, entry, pos, buf, n); }

static int new_img_handle(int entry, const char *name)
{
    for (int i = 5; i < MAXH; i++)
        if (htab[i] == H_FREE) { htab[i] = H_IMG; himg[i] = entry; hpos[i] = 0; snprintf(hname[i], sizeof hname[i], "%s", name); return i; }
    return -1;
}

static int new_handle(int fd, const char *name)
{
    for (int i = 5; i < MAXH; i++)
        if (htab[i] == H_FREE) { htab[i] = fd; snprintf(hname[i], sizeof hname[i], "%s", name); return i; }
    return -1;
}

static void dos_time(time_t t, uint16_t *dtime, uint16_t *ddate)
{
    struct tm tmv;
    localtime_r(&t, &tmv);
    *dtime = (uint16_t)((tmv.tm_hour << 11) | (tmv.tm_min << 5) | (tmv.tm_sec / 2));
    *ddate = (uint16_t)(((tmv.tm_year - 80) << 9) | ((tmv.tm_mon + 1) << 5) | tmv.tm_mday);
}

static int wild_match(const char *pat, const char *name)
{
    /* DOS 8.3 matching: compare base and extension separately */
    char pb[16] = "", pe[8] = "", nb[256] = "", ne[256] = "";
    const char *d;
    d = strchr(pat, '.');
    if (d) { snprintf(pb, sizeof pb, "%.*s", (int)(d - pat), pat); snprintf(pe, sizeof pe, "%s", d + 1); }
    else { snprintf(pb, sizeof pb, "%s", pat); strcpy(pe, ""); }
    d = strrchr(name, '.');
    if (d && d != name) { snprintf(nb, sizeof nb, "%.*s", (int)(d - name), name); snprintf(ne, sizeof ne, "%s", d + 1); }
    else { snprintf(nb, sizeof nb, "%s", name); ne[0] = 0; }
    if (strlen(nb) > 8 || strlen(ne) > 3) return 0;
    for (int part = 0; part < 2; part++) {
        const char *p = part ? pe : pb, *n = part ? ne : nb;
        if (part && !d && !strcmp(pe, "*")) continue;
        while (*p) {
            if (*p == '*') { n = ""; p = ""; break; }
            if (*p == '?') { p++; if (*n) n++; continue; }
            if (toupper((unsigned char)*p) != toupper((unsigned char)*n)) return 0;
            p++; n++;
        }
        if (*n) return 0;
    }
    return 1;
}

static int find_next(find_state *f, dtu_regs *r)
{
    struct dirent *de;
    uint8_t *dta = PTR(f->dta);
    if (f->img) {
        while (f->inext < cd_iso.n) {
            const IsoEntry *e = &cd_iso.e[f->inext++];
            if (e->parent != (f->idir == -2 ? -1 : f->idir) || !wild_match(f->pat, e->name)) continue;
            if (e->isdir && !(f->attr & 0x10)) continue;
            uint16_t t, dd;
            iso_dos_time(e->date, &t, &dd);
            dta[0x15] = e->isdir ? 0x11 : 0x21;          /* read-only, as on a CD */
            memcpy(dta + 0x16, &t, 2);
            memcpy(dta + 0x18, &dd, 2);
            memcpy(dta + 0x1A, &e->size, 4);
            memset(dta + 0x1E, 0, 13);
            for (int i = 0; i < 12 && e->name[i]; i++) dta[0x1E + i] = (uint8_t)e->name[i];
            CLR_CF();
            return 1;
        }
        f->img = 0;
        dos_err(r, 0x12);
        return 0;
    }
    while (f->d && (de = readdir(f->d))) {
        char hp[1400];
        struct stat st;
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!wild_match(f->pat, de->d_name)) continue;
        snprintf(hp, sizeof hp, "%s/%s", f->dir, de->d_name);
        if (stat(hp, &st)) continue;
        if (S_ISDIR(st.st_mode) && !(f->attr & 0x10)) continue;
        uint16_t t, dd;
        dos_time(st.st_mtime, &t, &dd);
        dta[0x15] = S_ISDIR(st.st_mode) ? 0x10 : 0x20;
        memcpy(dta + 0x16, &t, 2);
        memcpy(dta + 0x18, &dd, 2);
        uint32_t sz = (uint32_t)st.st_size;
        memcpy(dta + 0x1A, &sz, 4);
        memset(dta + 0x1E, 0, 13);
        for (int i = 0; i < 12 && de->d_name[i]; i++) dta[0x1E + i] = (uint8_t)toupper((unsigned char)de->d_name[i]);
        CLR_CF();
        return 1;
    }
    if (f->d) { closedir(f->d); f->d = NULL; }
    dos_err(r, 0x12);
    return 0;
}

static void dos_int21_call(dtu_regs *r);

/* DOS calls run on the game thread; a slow one (a disk or virus scanner that
   takes its time) holds up the game, so those are logged */
void dos_int21(dtu_regs *r)
{
    static int nlog;
    uint8_t ah = AH;
    double t = plat_now();
    dos_int21_call(r);
    t = plat_now() - t;
    if (t > 0.05 && nlog < 30) { nlog++; dtu_log("[dos] function %02Xh took %.0f ms", ah, t * 1000); }
}

static void dos_int21_call(dtu_regs *r)
{
    char hp[1200];
    uint8_t ah = AH;
    CLR_CF();
    switch (ah) {
    case 0x02: /* char out */
        dtu_log("[dos] putc '%c'", DL);
        break;
    case 0x09: { /* string out, $-terminated */
        char *s = PTR(EDX), buf[256]; int n = 0;
        while (s[n] != '$' && n < 255) { buf[n] = s[n]; n++; }
        buf[n] = 0;
        dtu_log("[dos] print \"%s\"", buf);
        break; }
    case 0x0E: cur_drive = DL; AL = 26; break;
    case 0x19: AL = (uint8_t)cur_drive; break;
    case 0x1A: dta_addr = EDX; break;
    case 0x2F: EBX = dta_addr; break;
    case 0x25: dpmi_set_vector(AL, EDX); break;
    case 0x35: EBX = dpmi_get_vector(AL); break;
    case 0x2A: { time_t t = (time_t)dos_clock_now(); struct tm tm; localtime_r(&t, &tm);
        CX = (uint16_t)(tm.tm_year + 1900); DH = (uint8_t)(tm.tm_mon + 1); DL = (uint8_t)tm.tm_mday; AL = (uint8_t)tm.tm_wday; break; }
    case 0x2C: {
        /* hours, minutes, seconds and hundredths from one reading of one clock, so
           that they move together as on a real PC (before 1.1.3 the seconds came
           from the clock of the PC and the hundredths from the program's own clock:
           the time could jump up to a second forward or back) */
        io_idle_poll();
        double n = dos_clock_now(); time_t t = (time_t)n; struct tm tm; localtime_r(&t, &tm);
        CH = (uint8_t)tm.tm_hour; CL = (uint8_t)tm.tm_min; DH = (uint8_t)tm.tm_sec;
        DL = (uint8_t)((int)((n - (double)t) * 100.0) % 100); break; }
    case 0x2B: case 0x2D: AL = 0; break;
    case 0x30: EAX = 0x00001606; /* DOS 6.22 */ EBX = 0; ECX = 0; break;
    case 0x33: DL = 0; break;
    case 0x36: AX = 64; BX = 0x7FFF; CX = 512; DX = 0xFFFF; break;
    case 0x3B: { /* chdir */
        const char *p = PTR(EDX);
        int dr = cur_drive;
        if (p[0] && p[1] == ':') { dr = toupper((unsigned char)p[0]) - 'A'; p += 2; }
        if (dr < 0 || dr >= 26 || strlen(p) > 100) { dos_err(r, 3); break; }
        if (*p == '\\') snprintf(cwd[dr], sizeof cwd[dr], "%s", p);
        else if (*p) { char t[400]; snprintf(t, sizeof t, "%s%s%s", cwd[dr], strcmp(cwd[dr], "\\") ? "\\" : "", p); snprintf(cwd[dr], sizeof cwd[dr], "%.120s", t); }
        dtu_log("[dos] chdir %s -> %c:%s", (char *)PTR(EDX), 'A' + dr, cwd[dr]);
        break; }
    case 0x39: case 0x3A:
        if (cd_image_entry(PTR(EDX)) != -3) { dos_err(r, 5); break; }
        if (!dos_host_path(PTR(EDX), hp, sizeof hp, ah == 0x3A)) { dos_err(r, 3); break; }
        if ((ah == 0x39 ? mkdir(hp, 0755) : rmdir(hp)) != 0 && errno != EEXIST) dos_err(r, errno_to_dos(errno));
        dtu_log("[dos] %s %s", ah == 0x39 ? "mkdir" : "rmdir", (char *)PTR(EDX));
        break;
    case 0x47: { /* getcwd */
        int dr = DL ? DL - 1 : cur_drive;
        snprintf(PTR(ESI), 64, "%s", cwd[dr] + 1);
        break; }
    case 0x3C: case 0x3D: case 0x5B: {
        const char *name = PTR(EDX);
        int flags, fd, h;
        if (ah == 0x3D) {
            int m = AL & 3;
            /* HMI SOS sound drivers are 16/32-bit DOS code loaded at run time;
               they cannot run natively. Without them the game runs silently. */
            {
                const char *b = strrchr(name, '\\'); b = b ? b + 1 : name;
                if (!strncasecmp(b, "HMI", 3) && strlen(b) > 4 && !strcasecmp(b + strlen(b) - 4, ".386")) {
                    dtu_log("[dos] open %s -> hidden (sound drivers are not supported yet)", name);
                    dos_err(r, 2);
                    break;
                }
            }
            flags = m == 0 ? O_RDONLY : m == 1 ? O_WRONLY : O_RDWR;
            int ie = cd_image_entry(name);
            if (ie != -3) {
                if (ie < 0 || cd_iso.e[ie].isdir) { dtu_log("[dos] open %s (mode %d) -> not found in the CD image", name, AL); dos_err(r, 2); break; }
                if (m != 0) { dos_err(r, 5); break; }
                h = new_img_handle(ie, name);
                if (h < 0) { dos_err(r, 4); break; }
                dtu_log("[dos] open %s -> handle %d (CD image, %u bytes)", name, h, cd_iso.e[ie].size);
                EAX = (uint32_t)h;
                break;
            }
            if (!dos_host_path(name, hp, sizeof hp, 1)) { dtu_log("[dos] open %s (mode %d) -> not found", name, AL); dos_err(r, 2); break; }
        } else {
            if (cd_image_entry(name) != -3) { dos_err(r, 5); break; }
            flags = O_RDWR | O_CREAT | (ah == 0x5B ? O_EXCL : O_TRUNC);
            if (!dos_host_path(name, hp, sizeof hp, 0)) { dtu_log("[dos] create %s -> no path", name); dos_err(r, 3); break; }
        }
        fd = open(hp, flags | OPEN_FLAGS, 0644);
        if (fd < 0) { dtu_log("[dos] %s %s -> errno %d", ah == 0x3D ? "open" : "create", name, errno); dos_err(r, errno_to_dos(errno)); break; }
        h = new_handle(fd, name);
        if (h < 0) { close(fd); dos_err(r, 4); break; }
        dtu_log("[dos] %s %s -> handle %d (%s)", ah == 0x3D ? "open" : "create", name, h, hp);
        EAX = (uint32_t)h;
        break; }
    case 0x6C: { /* extended open/create */
        const char *name = PTR(ESI);
        int fd, h, act = DL, flags;
        int m = BL & 3;
        flags = m == 0 ? O_RDONLY : m == 1 ? O_WRONLY : O_RDWR;
        {
            int ie = cd_image_entry(name);
            if (ie != -3) {
                if (ie < 0 || cd_iso.e[ie].isdir) { dos_err(r, 2); break; }
                if (m != 0 || (act & 3) == 2) { dos_err(r, 5); break; }
                h = new_img_handle(ie, name);
                if (h < 0) { dos_err(r, 4); break; }
                ECX = 1; EAX = (uint32_t)h;
                dtu_log("[dos] extopen %s -> handle %d (CD image)", name, h);
                break;
            }
        }
        int exists = dos_host_path(name, hp, sizeof hp, 1);
        if (!exists) {
            if (!(act & 0x10) || !dos_host_path(name, hp, sizeof hp, 0)) { dos_err(r, 2); break; }
            flags |= O_CREAT; ECX = 2;
        } else if ((act & 3) == 2) { flags |= O_TRUNC; ECX = 3; }
        else ECX = 1;
        fd = open(hp, flags | OPEN_FLAGS, 0644);
        if (fd < 0) { dos_err(r, errno_to_dos(errno)); break; }
        h = new_handle(fd, name);
        dtu_log("[dos] extopen %s -> handle %d", name, h);
        EAX = (uint32_t)h;
        break; }
    case 0x3E:
        if (BAD_HANDLE(BX)) { dos_err(r, 6); break; }
        if (BX > 4) { if (htab[BX] >= 0) close(htab[BX]); htab[BX] = H_FREE; }
        break;
    case 0x3F: {
        if (BAD_HANDLE(BX)) { dos_err(r, 6); break; }
        if (BX == 0) { EAX = 0; break; }
        if (htab[BX] == H_IMG) {
            uint32_t n = iso_read(&cd_iso, himg[BX], hpos[BX], PTR(EDX), ECX);
            hpos[BX] += n;
            EAX = n;
            break;
        }
        ssize_t n = read(htab[BX], PTR(EDX), ECX);
        if (n < 0) { dos_err(r, 5); break; }
        if (dtu_verbose > 1) dtu_log("[dos] read %d (%s) %u -> %zd", BX, hname[BX], ECX, n);
        EAX = (uint32_t)n;
        break; }
    case 0x40: {
        if (BAD_HANDLE(BX)) { dos_err(r, 6); break; }
        if (htab[BX] == H_IMG) { dos_err(r, 5); break; }
        if (BX == 1 || BX == 2) {
            char buf[512]; size_t n = ECX < 511 ? ECX : 511;
            memcpy(buf, PTR(EDX), n); buf[n] = 0;
            while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
            dtu_log("[dos] %s: %s", BX == 1 ? "stdout" : "stderr", buf);
            EAX = ECX; break;
        }
        if (ECX == 0) { /* truncate at current position */
            off_t pos = lseek(htab[BX], 0, SEEK_CUR);
            if (ftruncate(htab[BX], pos)) {}
            EAX = 0; break;
        }
        ssize_t n = write(htab[BX], PTR(EDX), ECX);
        if (n < 0) { dos_err(r, 5); break; }
        EAX = (uint32_t)n;
        break; }
    case 0x41:
        if (cd_image_entry(PTR(EDX)) != -3) { dos_err(r, 5); break; }
        if (!dos_host_path(PTR(EDX), hp, sizeof hp, 1) || unlink(hp)) { dos_err(r, 2); break; }
        dtu_log("[dos] delete %s", (char *)PTR(EDX));
        break;
    case 0x42: {
        if (BAD_HANDLE(BX)) { dos_err(r, 6); break; }
        off_t o = (off_t)(int32_t)(((uint32_t)CX << 16) | DX);
        if (htab[BX] == H_IMG) {
            int64_t np = (AL == 0 ? 0 : AL == 1 ? (int64_t)hpos[BX] : (int64_t)cd_iso.e[himg[BX]].size) + (int64_t)o;
            if (np < 0) { dos_err(r, 0x19); break; }
            hpos[BX] = (uint32_t)np;
            AX = (uint16_t)np; DX = (uint16_t)(np >> 16);
            break;
        }
        off_t res = lseek(htab[BX], o, AL == 0 ? SEEK_SET : AL == 1 ? SEEK_CUR : SEEK_END);
        if (res < 0) { dos_err(r, 0x19); break; }
        AX = (uint16_t)res; DX = (uint16_t)(res >> 16);
        break; }
    case 0x43:
        {
            int ie = cd_image_entry(PTR(EDX));
            if (ie != -3) {
                if (ie == -1) { dos_err(r, 2); break; }
                if (AL == 0) CX = (ie == -2 || cd_iso.e[ie].isdir) ? 0x11 : 0x21;
                else dos_err(r, 5);
                break;
            }
        }
        if (!dos_host_path(PTR(EDX), hp, sizeof hp, 1)) { dtu_log("[dos] attr %s -> not found", (char *)PTR(EDX)); dos_err(r, 2); break; }
        if (AL == 0) { struct stat st; stat(hp, &st); CX = S_ISDIR(st.st_mode) ? 0x10 : 0x20; }
        break;
    case 0x44:
        switch (AL) {
        case 0x00:
            if (BAD_HANDLE(BX)) { dos_err(r, 6); break; }
            DX = BX <= 2 ? (BX == 0 ? 0x80C1 : 0x80C2) : (uint16_t)cur_drive;
            break;
        case 0x01: break;
        case 0x08: AX = (BL == cd_letter + 1) ? 0 : 1; break;
        case 0x09: DX = (BL == cd_letter + 1) ? 0x1000 : 0; break;
        case 0x0E: AL = 0; break;
        default: dtu_log("[dos] ioctl %02X", AL); dos_err(r, 1); break;
        }
        break;
    case 0x45: {
        if (BAD_HANDLE(BX)) { dos_err(r, 6); break; }
        if (htab[BX] == H_IMG) { int h = new_img_handle(himg[BX], hname[BX]); if (h < 0) { dos_err(r, 4); break; } hpos[h] = hpos[BX]; EAX = (uint32_t)h; break; }
        int h = new_handle(dup(htab[BX]), hname[BX]);
        EAX = (uint32_t)h; break; }
    case 0x4E: {
        const char *spec = PTR(EDX);
        char dirpart[260], *bs;
        find_state *f = NULL;
        for (int i = 0; i < 8; i++) if (fs[i].dta == dta_addr) { f = &fs[i]; break; }
        if (!f) for (int i = 0; i < 8; i++) if (!fs[i].d && !fs[i].img) { f = &fs[i]; break; }
        if (!f) { f = &fs[0]; }
        if (f->d) { closedir(f->d); f->d = NULL; }
        snprintf(dirpart, sizeof dirpart, "%s", spec);
        bs = strrchr(dirpart, '\\');
        if (!bs) bs = strrchr(dirpart, ':');
        if (bs) { snprintf(f->pat, sizeof f->pat, "%s", bs + 1); bs[1] = 0; }
        else { snprintf(f->pat, sizeof f->pat, "%s", dirpart); strcpy(dirpart, "."); }
        f->dta = dta_addr; f->attr = CX; f->img = 0;
        {
            int ie = cd_image_entry(dirpart);
            if (ie != -3) {
                if (ie == -1 || (ie >= 0 && !cd_iso.e[ie].isdir)) { dtu_log("[dos] findfirst %s -> no dir (CD image)", spec); dos_err(r, 3); break; }
                f->img = 1; f->idir = ie; f->inext = 0;
                if (find_next(f, r)) dtu_log("[dos] findfirst %s -> %s (CD image)", spec, (char *)PTR(dta_addr + 0x1E));
                else { dtu_log("[dos] findfirst %s -> none (CD image)", spec); dos_err(r, 2); }
                break;
            }
        }
        if (!dos_host_path(dirpart, f->dir, sizeof f->dir, 1)) { dtu_log("[dos] findfirst %s -> no dir", spec); dos_err(r, 3); break; }
        f->d = opendir(f->dir);
        if (find_next(f, r)) dtu_log("[dos] findfirst %s -> %s", spec, (char *)PTR(dta_addr + 0x1E));
        else { dtu_log("[dos] findfirst %s -> none", spec); dos_err(r, 2); }
        break; }
    case 0x4F: {
        find_state *f = NULL;
        for (int i = 0; i < 8; i++) if (fs[i].dta == dta_addr) { f = &fs[i]; break; }
        if (!f) { dos_err(r, 0x12); break; }
        find_next(f, r);
        break; }
    case 0x56: {
        char hp2[1200];
        if (cd_image_entry(PTR(EDX)) != -3 || cd_image_entry(PTR(EDI)) != -3) { dos_err(r, 5); break; }
        if (!dos_host_path(PTR(EDX), hp, sizeof hp, 1) || !dos_host_path(PTR(EDI), hp2, sizeof hp2, 0) || rename(hp, hp2)) { dos_err(r, 2); break; }
        dtu_log("[dos] rename %s -> %s", (char *)PTR(EDX), (char *)PTR(EDI));
        break; }
    case 0x57:
        if (BAD_HANDLE(BX)) { dos_err(r, 6); break; }
        if (htab[BX] == H_IMG) { if (AL == 0) { uint16_t t, d; iso_dos_time(cd_iso.e[himg[BX]].date, &t, &d); CX = t; DX = d; } break; }
        if (AL == 0) { struct stat st; uint16_t t, d; fstat(htab[BX], &st); dos_time(st.st_mtime, &t, &d); CX = t; DX = d; }
        break;
    case 0x48: dtu_log("[dos] alloc %u paras", BX); { uint32_t mx; uint32_t s = dosmem_alloc(BX, &mx); if (s) AX = (uint16_t)s; else { BX = (uint16_t)mx; dos_err(r, 8); } } break;
    case 0x49: break;
    case 0x4A: break;
    case 0x4C:
        dtu_log("[dos] exit(%d)", AL);
        dtu_exit(AL);
        break;
    case 0x62: EBX = 0x24; break;
    case 0x68: break;
    case 0xFF:
        if (AL == 0x00 && DX == 0x0078) { EAX = 0xFFFF3447; break; } /* DOS/4GW present */
        /* fallthrough */
    default:
        dtu_log("[dos] unhandled int 21h AX=%04X BX=%04X CX=%04X DX=%04X", AX, BX, CX, DX);
        dos_err(r, 1);
        break;
    }
}

/* fake CD-ROM device driver header, reachable from real mode */
static void mscdex_init(void)
{
    static int done;
    uint8_t *h = PTR(CDDEV_ADDR);
    if (done) return;
    done = 1;
    memset(h, 0, 32);
    *(uint32_t *)h = 0xFFFFFFFFu;
    *(uint16_t *)(h + 4) = 0xC800;
    memcpy(h + 10, "MSCD001 ", 8);
    h[20] = (uint8_t)(cd_letter + 1);
    h[21] = 1;
}

/* device driver request (int 2Fh AX=1510h), request header at linear 'rq' */
static void mscdex_request(uint32_t rq)
{
    uint8_t *h = PTR(rq);
    uint8_t cmd = h[2];
    uint16_t status = 0x0100;                 /* done */
    dtu_log("[mscdex] request cmd %02X len %d sub %d ctl %d", cmd, h[0], h[1], (cmd == 3 || cmd == 12) ? *(uint8_t *)PTR((((*(uint32_t *)(h + 14)) >> 16) << 4) + ((*(uint32_t *)(h + 14)) & 0xFFFF)) : -1);
    if (cmd == 3 || cmd == 12) {              /* IOCTL input / output */
        uint32_t fp = *(uint32_t *)(h + 14);
        uint8_t *cb = PTR(((fp >> 16) << 4) + (fp & 0xFFFF));
        switch (cb[0]) {
        case 0: *(uint32_t *)(cb + 1) = ((CDDEV_ADDR >> 4) << 16); break;   /* device header address */
        case 6: *(uint32_t *)(cb + 1) = 0x00000202u; break;                 /* door closed, data+audio, no disc change */
        case 7: cb[1] = 0; *(uint16_t *)(cb + 2) = 2048; break;              /* sector size */
        case 8: *(uint32_t *)(cb + 1) = 300000; break;                       /* volume size */
        case 9: cb[1] = 1; break;                                            /* media not changed */
        case 10: cb[1] = 1; cb[2] = 1; *(uint32_t *)(cb + 3) = 0x00203000; break; /* audio disk info: 1 data track */
        case 11: *(uint32_t *)(cb + 2) = 0x00000200; cb[6] = 0x40; break;     /* track info: data track */
        case 12: memset(cb + 1, 0, 10); break;
        case 15: memset(cb + 1, 0, 10); break;                               /* audio status */
        default: dtu_log("[mscdex] ioctl control code %d", cb[0]); break;
        }
    } else if (cmd == 0x84 || cmd == 0x85 || cmd == 0x88 || cmd == 13 || cmd == 14 || cmd == 7) {
        /* play/stop/resume audio, open/close: accepted */
    } else {
        dtu_log("[mscdex] device command %02X", cmd);
        status = 0x8103;                      /* unknown command */
    }
    *(uint16_t *)(h + 3) = status;
}

/* multiplex: MSCDEX, Windows/DPMI checks. Pointers (ES:BX) arrive as linear in EBX. */
void dos_int2f(dtu_regs *r)
{
    mscdex_init();
    dtu_log("[mscdex] int 2Fh AX=%04X BX=%04X CX=%04X", AX, BX, CX);
    switch (AX) {
    case 0x1501: { uint8_t *b = PTR(EBX); b[0] = 0; *(uint32_t *)(b + 1) = (CDDEV_ADDR >> 4) << 16; break; }
    case 0x1510: mscdex_request(EBX); break;
    case 0x1500: BX = dtu_cd_dir[0] ? 1 : 0; CX = (uint16_t)cd_letter; break;
    case 0x150B: AX = (CX == cd_letter && dtu_cd_dir[0]) ? 0x5AD8 : 0; BX = 0xADAD; break;
    case 0x150C: BX = 0x0215; break;
    case 0x150D: *(uint8_t *)PTR(EBX) = (uint8_t)cd_letter; break;
    case 0x1600: AL = 0; break;
    case 0x1680: AL = 0; break;
    case 0x1687: AX = 1; break;
    default:
        dtu_log("[dos] unhandled int 2Fh AX=%04X BX=%04X CX=%04X", AX, BX, CX);
        break;
    }
}
