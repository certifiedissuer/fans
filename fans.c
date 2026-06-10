/*
 * fans — simple fan control for Apple Silicon MacBooks (M1–M4).
 *
 * Talks directly to the SMC via IOKit. Presets write a config file;
 * a root LaunchDaemon (`fans daemon`) enforces the preset forever,
 * including across reboots and sleep/wake resets, with a thermal
 * safety override (forces 100% when any sensor passes 92°C).
 *
 * Build:   clang -O2 -framework IOKit -o fans fans.c
 * Install: sudo ./fans install
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <math.h>
#include <sys/stat.h>
#include <mach-o/dyld.h>
#include <IOKit/IOKitLib.h>

#define CONFIG_PATH   "/usr/local/etc/fans.conf"
#define BIN_PATH      "/usr/local/bin/fans"
#define PLIST_PATH    "/Library/LaunchDaemons/com.fans.daemon.plist"
#define LAUNCH_LABEL  "com.fans.daemon"
#define LOG_PATH      "/var/log/fans.log"

#define SAFETY_HOT    92.0   /* force 100% at or above this (°C) */
#define SAFETY_COOL   80.0   /* release override below this (°C) */
#define MAX_FANS      8

/* ---------------- SMC protocol (AppleSMC user client) ---------------- */

#define KERNEL_INDEX_SMC      2
#define SMC_CMD_READ_BYTES    5
#define SMC_CMD_WRITE_BYTES   6
#define SMC_CMD_READ_INDEX    8
#define SMC_CMD_READ_KEYINFO  9

#define SMC_RESULT_OK         0
#define SMC_RESULT_NOT_FOUND  0x84

typedef struct {
    char     major, minor, build, reserved;
    uint16_t release;
} SMCVers;

typedef struct {
    uint16_t version, length;
    uint32_t cpuPLimit, gpuPLimit, memPLimit;
} SMCPLimit;

typedef struct {
    uint32_t dataSize;
    uint32_t dataType;
    char     dataAttributes;
} SMCKeyInfo;

typedef struct {
    uint32_t   key;
    SMCVers    vers;
    SMCPLimit  pLimitData;
    SMCKeyInfo keyInfo;
    char       result;
    char       status;
    char       data8;
    uint32_t   data32;
    uint8_t    bytes[32];
} SMCParam;

static io_connect_t g_conn = 0;

static uint32_t key4(const char *s) {
    return ((uint32_t)s[0] << 24) | ((uint32_t)s[1] << 16) |
           ((uint32_t)s[2] << 8)  |  (uint32_t)s[3];
}

static void key4str(uint32_t k, char out[5]) {
    out[0] = (char)(k >> 24); out[1] = (char)(k >> 16);
    out[2] = (char)(k >> 8);  out[3] = (char)k; out[4] = 0;
}

static int smc_open(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("AppleSMC"));
    if (!svc) { fprintf(stderr, "fans: AppleSMC service not found\n"); return -1; }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &g_conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "fans: cannot open SMC connection (0x%x)\n", kr);
        return -1;
    }
    return 0;
}

static void smc_close(void) { if (g_conn) IOServiceClose(g_conn); g_conn = 0; }

static kern_return_t smc_call(SMCParam *in, SMCParam *out) {
    size_t outSize = sizeof(SMCParam);
    return IOConnectCallStructMethod(g_conn, KERNEL_INDEX_SMC,
                                     in, sizeof(SMCParam), out, &outSize);
}

/* Returns 0 on success, SMC result code or -1 on transport error. */
static int smc_key_info(uint32_t key, SMCKeyInfo *info) {
    SMCParam in = {0}, out = {0};
    in.key = key;
    in.data8 = SMC_CMD_READ_KEYINFO;
    if (smc_call(&in, &out) != KERN_SUCCESS) return -1;
    if (out.result != SMC_RESULT_OK) return out.result;
    *info = out.keyInfo;
    return 0;
}

static int smc_read_raw(uint32_t key, SMCKeyInfo *info, uint8_t bytes[32]) {
    int r = smc_key_info(key, info);
    if (r) return r;
    SMCParam in = {0}, out = {0};
    in.key = key;
    in.keyInfo.dataSize = info->dataSize;
    in.data8 = SMC_CMD_READ_BYTES;
    if (smc_call(&in, &out) != KERN_SUCCESS) return -1;
    if (out.result != SMC_RESULT_OK) return out.result;
    memcpy(bytes, out.bytes, 32);
    return 0;
}

/* Decode an SMC value to double. Returns 0 on success. */
static int smc_decode(const SMCKeyInfo *info, const uint8_t *b, double *val) {
    uint32_t t = info->dataType;
    if (t == key4("flt ")) { float f; memcpy(&f, b, 4); *val = f; return 0; }
    if (t == key4("ui8 ")) { *val = b[0]; return 0; }
    if (t == key4("ui16")) { *val = (b[0] << 8) | b[1]; return 0; }
    if (t == key4("ui32")) { *val = ((uint32_t)b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]; return 0; }
    if (t == key4("fpe2")) { *val = ((b[0] << 8) | b[1]) / 4.0; return 0; }
    if (t == key4("sp78")) { *val = (double)(int16_t)((b[0] << 8) | b[1]) / 256.0; return 0; }
    if (t == key4("ioft")) { uint64_t u = 0; memcpy(&u, b, 8); *val = (double)u / 65536.0; return 0; }
    return -1;
}

static int smc_read_val(const char *key, double *val) {
    SMCKeyInfo info; uint8_t b[32];
    int r = smc_read_raw(key4(key), &info, b);
    if (r) return r;
    return smc_decode(&info, b, val);
}

/* Encode and write a value using the key's native type. */
static int smc_write_val(const char *key, double val) {
    SMCKeyInfo info;
    int r = smc_key_info(key4(key), &info);
    if (r) return r;

    SMCParam in = {0}, out = {0};
    in.key = key4(key);
    in.keyInfo.dataSize = info.dataSize;
    in.data8 = SMC_CMD_WRITE_BYTES;

    uint32_t t = info.dataType;
    if (t == key4("flt ")) { float f = (float)val; memcpy(in.bytes, &f, 4); }
    else if (t == key4("ui8 ")) { in.bytes[0] = (uint8_t)val; }
    else if (t == key4("ui16")) { uint16_t v = (uint16_t)val; in.bytes[0] = v >> 8; in.bytes[1] = v & 0xff; }
    else if (t == key4("fpe2")) { uint16_t v = (uint16_t)(val * 4); in.bytes[0] = v >> 8; in.bytes[1] = v & 0xff; }
    else return -2;

    kern_return_t kr = smc_call(&in, &out);
    if (kr == kIOReturnNotPrivileged) return -3;
    if (kr != KERN_SUCCESS) return -1;
    if (out.result != SMC_RESULT_OK) return out.result;
    return 0;
}

/* ---------------- Fans ---------------- */

typedef struct {
    double min, max, actual, target;
    int mode;       /* 0 = auto, 1 = forced */
    int has_mode;   /* fan has F{i}Md key */
} Fan;

static int fan_count(void) {
    double n;
    if (smc_read_val("FNum", &n)) return 0;
    if (n < 0 || n > MAX_FANS) return 0;
    return (int)n;
}

static int read_fan(int i, Fan *f) {
    char k[5];
    memset(f, 0, sizeof(*f));
    snprintf(k, 5, "F%dMn", i); if (smc_read_val(k, &f->min)) return -1;
    snprintf(k, 5, "F%dMx", i); if (smc_read_val(k, &f->max)) return -1;
    snprintf(k, 5, "F%dAc", i); smc_read_val(k, &f->actual);
    snprintf(k, 5, "F%dTg", i); smc_read_val(k, &f->target);
    double md;
    snprintf(k, 5, "F%dMd", i);
    if (smc_read_val(k, &md) == 0) { f->mode = (int)md; f->has_mode = 1; }
    return 0;
}

/* Set one fan to forced mode at `rpm`, or back to auto if rpm < 0.
 * Uses F{i}Md (Apple Silicon / modern Intel) with FS! bitmask fallback. */
static int set_fan(int i, double rpm) {
    char k[5];
    int forced = rpm >= 0;

    snprintf(k, 5, "F%dMd", i);
    int r = smc_write_val(k, forced ? 1 : 0);
    if (r == SMC_RESULT_NOT_FOUND) {
        double fs = 0;
        smc_read_val("FS! ", &fs);
        uint16_t bits = (uint16_t)fs;
        if (forced) bits |= (1 << i); else bits &= ~(1 << i);
        r = smc_write_val("FS! ", bits);
    }
    if (r) return r;

    if (forced) {
        snprintf(k, 5, "F%dTg", i);
        return smc_write_val(k, rpm);
    }
    return 0;
}

/* Apply percent of each fan's min..max range; pct < 0 means auto.
 * Returns 0 if all fans applied. */
static int apply_percent(double pct) {
    int n = fan_count();
    if (n == 0) { fprintf(stderr, "fans: no fans reported by SMC\n"); return -1; }
    int err = 0;
    for (int i = 0; i < n; i++) {
        if (pct < 0) { err |= set_fan(i, -1); continue; }
        Fan f;
        if (read_fan(i, &f)) { err = -1; continue; }
        double rpm = f.min + (f.max - f.min) * pct / 100.0;
        err |= set_fan(i, rpm);
    }
    return err;
}

/* ---------------- Temperature ---------------- */

/* Hottest 'T*' float sensor. Key list cached after first scan. */
static uint32_t g_tkeys[512];
static int g_ntkeys = -1;

static void scan_temp_keys(void) {
    g_ntkeys = 0;
    double total;
    if (smc_read_val("#KEY", &total)) return;
    for (uint32_t i = 0; i < (uint32_t)total && g_ntkeys < 512; i++) {
        SMCParam in = {0}, out = {0};
        in.data8 = SMC_CMD_READ_INDEX;
        in.data32 = i;
        if (smc_call(&in, &out) != KERN_SUCCESS || out.result != SMC_RESULT_OK) continue;
        if ((char)(out.key >> 24) != 'T') continue;
        SMCKeyInfo info;
        if (smc_key_info(out.key, &info)) continue;
        if (info.dataType == key4("flt ") || info.dataType == key4("sp78"))
            g_tkeys[g_ntkeys++] = out.key;
    }
}

static double max_temp(char hottest[5]) {
    if (g_ntkeys < 0) scan_temp_keys();
    double best = -1;
    if (hottest) hottest[0] = 0;
    for (int i = 0; i < g_ntkeys; i++) {
        SMCKeyInfo info; uint8_t b[32]; double v;
        if (smc_read_raw(g_tkeys[i], &info, b)) continue;
        if (smc_decode(&info, b, &v)) continue;
        if (v < 5 || v > 130) continue;  /* skip disabled/bogus sensors */
        if (v > best) { best = v; if (hottest) key4str(g_tkeys[i], hottest); }
    }
    return best;
}

/* ---------------- Config ---------------- */

typedef struct {
    char name[32];
    double pct;   /* -1 = auto */
} Preset;

static const Preset PRESETS[] = {
    { "auto",   -1 },
    { "quiet",  20 },
    { "medium", 50 },
    { "high",   75 },
    { "max",   100 },
};
#define NPRESETS (sizeof(PRESETS) / sizeof(PRESETS[0]))

static int load_config(Preset *p) {
    FILE *fp = fopen(CONFIG_PATH, "r");
    if (!fp) return -1;
    char name[32]; double pct;
    int n = fscanf(fp, "%31s %lf", name, &pct);
    fclose(fp);
    if (n < 1) return -1;
    strlcpy(p->name, name, sizeof(p->name));
    p->pct = (n == 2) ? pct : -1;
    if (strcmp(name, "auto") == 0) p->pct = -1;
    if (p->pct > 100) p->pct = 100;
    return 0;
}

static int save_config(const Preset *p) {
    FILE *fp = fopen(CONFIG_PATH, "w");
    if (!fp) return -1;
    if (p->pct < 0) fprintf(fp, "auto\n");
    else fprintf(fp, "%s %.0f\n", p->name, p->pct);
    fclose(fp);
    return 0;
}

/* ---------------- Commands ---------------- */

static int cmd_status(void) {
    int n = fan_count();
    if (n == 0) { fprintf(stderr, "fans: no fans reported by SMC\n"); return 1; }
    for (int i = 0; i < n; i++) {
        Fan f;
        if (read_fan(i, &f)) { printf("Fan %d: unavailable\n", i + 1); continue; }
        printf("Fan %d: %4.0f RPM  (target %.0f, range %.0f-%.0f, %s)\n",
               i + 1, f.actual, f.target, f.min, f.max,
               f.has_mode ? (f.mode ? "manual" : "auto") : "auto");
    }
    char hot[5];
    double t = max_temp(hot);
    if (t > 0) printf("Hottest sensor: %.1f°C (%s)\n", t, hot);

    Preset p;
    if (load_config(&p) == 0) {
        if (p.pct < 0) printf("Preset: auto\n");
        else printf("Preset: %s (%.0f%%)\n", p.name, p.pct);
    }
    struct stat st;
    if (stat(PLIST_PATH, &st) != 0)
        printf("Daemon: not installed - run 'sudo fans install'\n");
    return 0;
}

static int set_preset(const char *name, double pct) {
    Preset p;
    strlcpy(p.name, name, sizeof(p.name));
    p.pct = pct;

    int saved = (save_config(&p) == 0);

    if (geteuid() == 0) {
        int r = apply_percent(pct);
        if (r) { fprintf(stderr, "fans: SMC write failed (%d)\n", r); return 1; }
        printf("Applied '%s'%s.\n", name, saved ? "" : " (config not saved)");
        if (!saved)
            fprintf(stderr, "fans: warning: could not write %s - preset won't persist\n", CONFIG_PATH);
        return 0;
    }

    if (saved) {
        struct stat st;
        if (stat(PLIST_PATH, &st) == 0) {
            printf("Preset '%s' saved - daemon applies it within 5 seconds.\n", name);
            return 0;
        }
        fprintf(stderr, "fans: preset saved but daemon is not installed.\n"
                        "Run: sudo fans install\n");
        return 1;
    }

    fprintf(stderr, "fans: need privileges. Run: sudo fans %s\n"
                    "(or 'sudo fans install' once - then presets work without sudo)\n", name);
    return 1;
}

/* ---------------- Daemon ---------------- */

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int sig) { (void)sig; g_stop = 1; }

static int cmd_daemon(void) {
    if (geteuid() != 0) {
        fprintf(stderr, "fans: daemon must run as root\n");
        return 1;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    setlinebuf(stdout);

    printf("fans daemon started (%d fans)\n", fan_count());

    Preset want = { "auto", -1 };
    load_config(&want);
    time_t cfg_mtime = 0;
    int overheating = 0;
    int last_applied_ok = 0;
    double last_pct = -999;

    while (!g_stop) {
        /* Pick up config changes. */
        struct stat st;
        if (stat(CONFIG_PATH, &st) == 0 && st.st_mtime != cfg_mtime) {
            cfg_mtime = st.st_mtime;
            if (load_config(&want) == 0)
                printf("config: %s (%.0f%%)\n", want.name, want.pct);
        }

        /* Thermal safety override. */
        double t = max_temp(NULL);
        if (!overheating && t >= SAFETY_HOT) {
            overheating = 1;
            printf("SAFETY: %.1fC >= %.0fC - forcing fans to 100%%\n", t, SAFETY_HOT);
        } else if (overheating && t > 0 && t <= SAFETY_COOL) {
            overheating = 0;
            last_pct = -999; /* force re-apply of preset */
            printf("SAFETY: cooled to %.1fC - restoring preset '%s'\n", t, want.name);
        }

        double pct = overheating ? 100 : want.pct;

        /* Re-apply when the preset changed or the SMC drifted
         * (sleep/wake and macOS thermal daemon can reset fan mode). */
        int drift = 0;
        if (pct != last_pct || !last_applied_ok) {
            drift = 1;
        } else {
            Fan f;
            if (read_fan(0, &f) == 0 && f.has_mode) {
                int want_mode = pct < 0 ? 0 : 1;
                if (f.mode != want_mode) drift = 1;
            }
        }
        if (drift) {
            last_applied_ok = (apply_percent(pct) == 0);
            if (last_applied_ok) last_pct = pct;
            else printf("warning: failed to apply %.0f%%, retrying\n", pct);
        }

        for (int i = 0; i < 50 && !g_stop; i++) usleep(100000); /* 5s */
    }

    printf("fans daemon stopping - restoring auto fan control\n");
    apply_percent(-1);
    return 0;
}

/* ---------------- Install / uninstall ---------------- */

static const char *PLIST_CONTENT =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n<dict>\n"
    "\t<key>Label</key><string>" LAUNCH_LABEL "</string>\n"
    "\t<key>ProgramArguments</key>\n\t<array>\n"
    "\t\t<string>" BIN_PATH "</string>\n"
    "\t\t<string>daemon</string>\n"
    "\t</array>\n"
    "\t<key>RunAtLoad</key><true/>\n"
    "\t<key>KeepAlive</key><true/>\n"
    "\t<key>StandardOutPath</key><string>" LOG_PATH "</string>\n"
    "\t<key>StandardErrorPath</key><string>" LOG_PATH "</string>\n"
    "</dict>\n</plist>\n";

static int cmd_install(void) {
    if (geteuid() != 0) {
        fprintf(stderr, "fans: install needs root. Run: sudo fans install\n");
        return 1;
    }

    char self[1024];
    uint32_t sz = sizeof(self);
    if (_NSGetExecutablePath(self, &sz) != 0) {
        fprintf(stderr, "fans: cannot determine own path\n");
        return 1;
    }

    system("mkdir -p /usr/local/bin /usr/local/etc");

    char realself[1024];
    if (realpath(self, realself) && strcmp(realself, BIN_PATH) != 0) {
        char cmd[2200];
        snprintf(cmd, sizeof(cmd), "cp '%s' '%s' && chmod 755 '%s'",
                 realself, BIN_PATH, BIN_PATH);
        if (system(cmd) != 0) { fprintf(stderr, "fans: copy to %s failed\n", BIN_PATH); return 1; }
    }

    /* Config: root:admin 664 so admin users can switch presets without sudo. */
    struct stat st;
    if (stat(CONFIG_PATH, &st) != 0) {
        Preset p = { "auto", -1 };
        save_config(&p);
    }
    system("chown root:admin " CONFIG_PATH " && chmod 664 " CONFIG_PATH);

    FILE *fp = fopen(PLIST_PATH, "w");
    if (!fp) { fprintf(stderr, "fans: cannot write %s\n", PLIST_PATH); return 1; }
    fputs(PLIST_CONTENT, fp);
    fclose(fp);
    chmod(PLIST_PATH, 0644);

    system("launchctl bootout system/" LAUNCH_LABEL " 2>/dev/null; "
           "launchctl bootstrap system " PLIST_PATH);

    if (system("launchctl print system/" LAUNCH_LABEL " >/dev/null 2>&1") != 0) {
        fprintf(stderr, "fans: daemon failed to start - check %s\n", LOG_PATH);
        return 1;
    }

    printf("Installed. Daemon is running and starts at every boot.\n"
           "Try: fans status | fans quiet | fans max | fans auto\n"
           "Log: %s\n", LOG_PATH);
    return 0;
}

static int cmd_uninstall(void) {
    if (geteuid() != 0) {
        fprintf(stderr, "fans: uninstall needs root. Run: sudo fans uninstall\n");
        return 1;
    }
    system("launchctl bootout system/" LAUNCH_LABEL " 2>/dev/null");
    apply_percent(-1);  /* hand fans back to macOS */
    unlink(PLIST_PATH);
    unlink(CONFIG_PATH);
    unlink(BIN_PATH);
    printf("Uninstalled. Fans are back under automatic macOS control.\n");
    return 0;
}

/* ---------------- Main ---------------- */

static void usage(void) {
    printf("fans - fan control for Apple Silicon MacBooks\n\n"
           "Usage:\n"
           "  fans status          show fans, temperature, current preset\n"
           "  fans auto            macOS controls the fans (default)\n"
           "  fans quiet           20%%\n"
           "  fans medium          50%%\n"
           "  fans high            75%%\n"
           "  fans max             100%%\n"
           "  fans set <0-100>     custom percent of each fan's range\n"
           "  sudo fans install    install + start the background daemon\n"
           "  sudo fans uninstall  remove everything, restore auto\n");
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(); return 1; }
    const char *cmd = argv[1];

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
        usage();
        return 0;
    }

    if (smc_open()) return 1;
    atexit(smc_close);

    if (strcmp(cmd, "status") == 0)    return cmd_status();
    if (strcmp(cmd, "daemon") == 0)    return cmd_daemon();
    if (strcmp(cmd, "install") == 0)   return cmd_install();
    if (strcmp(cmd, "uninstall") == 0) return cmd_uninstall();

    if (strcmp(cmd, "set") == 0) {
        if (argc < 3) { fprintf(stderr, "fans: set needs a percent (0-100)\n"); return 1; }
        char *end;
        double pct = strtod(argv[2], &end);
        if (*end || pct < 0 || pct > 100) {
            fprintf(stderr, "fans: percent must be 0-100\n");
            return 1;
        }
        char name[32];
        snprintf(name, sizeof(name), "custom");
        return set_preset(name, pct);
    }

    for (size_t i = 0; i < NPRESETS; i++)
        if (strcmp(cmd, PRESETS[i].name) == 0)
            return set_preset(PRESETS[i].name, PRESETS[i].pct);

    fprintf(stderr, "fans: unknown command '%s'\n\n", cmd);
    usage();
    return 1;
}
