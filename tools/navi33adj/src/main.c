// SPDX-License-Identifier: LGPL-3.0-or-later
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"
#include "smu.h"

#define EXIT_USAGE   1
#define EXIT_DEVICE  2
#define EXIT_SMU     3
#define EXIT_VERIFY  4

#define GFXCLK_MIN_AUTO 0u
#define GFXCLK_MAX_AUTO 0xffffu

static void usage(FILE *out)
{
    fputs(
        "Usage:\n"
        "  navi33adj -i\n"
        "  navi33adj --ppt-limit=<mW>\n"
        "  navi33adj -p <mW>\n"
        "  navi33adj --freq-info\n"
        "  navi33adj --gfx-min=<MHz|auto>\n"
        "  navi33adj --gfx-max=<MHz|auto>\n"
        "  navi33adj --install-driver\n"
        "  navi33adj --uninstall-driver\n"
        "\n"
        "Options:\n"
        "  -i, --info             Show GPU, SMU status and current PPT limit\n"
        "  -p, --ppt-limit=<mW>   Set PPT limit in milliwatts (60..120 W, 1 W steps)\n"
        "  --freq-info            Read DPM frequency ranges and levels\n"
        "  --gfx-min=<MHz|auto>   Set GFXCLK soft min; auto restores firmware control\n"
        "  --gfx-max=<MHz|auto>   Set GFXCLK soft max; auto restores firmware control\n"
        "  --install-driver       Install/start InpOut for later commands\n"
        "  --uninstall-driver     Stop/remove InpOut and its driver file\n"
        "  -h, --help             Show this help\n"
        "\n"
        "Limits are volatile and may reset on reboot or driver power-state change.\n"
        "Above 100 W requires a rated VBIOS and cooling.\n",
        out);
}

static int parse_gfx_freq(const char *s, uint32_t auto_value, uint32_t *mhz)
{
    char *end = NULL;
    unsigned long v;
    if (!strcmp(s, "auto")) {
        *mhz = auto_value;
        return 0;
    }
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno || !s[0] || *end || s[0] == '-' || v == 0 || v >= 0xfffful)
        return -1;
    *mhz = (uint32_t)v;
    return 0;
}

static int read_dpm_limit(struct gpu *gpu, struct gpu_wake *wake,
                          enum smu_dpm_limit which, uint32_t clk_id,
                          uint32_t *mhz, char *err, size_t errlen)
{
    int attempt;
    for (attempt = 0; attempt < 12; attempt++) {
        if (wake)
            gpu_wake_touch(wake);
        if (smu_get_dpm_limit(gpu, which, clk_id, mhz, err, errlen) == 0) {
            if (*mhz > 0 && *mhz < 100000)
                return 0;
            snprintf(err, errlen, "SMU returned implausible DPM frequency %u MHz", *mhz);
        }
        Sleep(5);
    }
    return -1;
}

static int read_dpm_level(struct gpu *gpu, struct gpu_wake *wake, uint32_t clk_id,
                          uint32_t index, uint32_t *mhz, char *err, size_t errlen)
{
    int attempt;
    for (attempt = 0; attempt < 6; attempt++) {
        if (wake)
            gpu_wake_touch(wake);
        if (smu_get_dpm_level(gpu, clk_id, index, mhz, err, errlen) == 0) {
            if (*mhz > 0 && *mhz < 100000)
                return 0;
            snprintf(err, errlen, "SMU returned implausible DPM level %u MHz", *mhz);
        }
        Sleep(5);
    }
    return -1;
}

static void print_dpm_info(struct gpu *gpu, struct gpu_wake *wake)
{
    static const char *const names[13] = {
        "GFXCLK", "SOCCLK", "UCLK", "FCLK", "DCLK_0", "VCLK_0", "DCLK_1",
        "VCLK_1", "DISPCLK", "DPPCLK", "DPREFCLK", "DCFCLK", "DTBCLK"
    };
    char err[160] = "";
    uint32_t clk;

    for (clk = 0; clk < 13; clk++) {
        uint32_t min = 0, max = 0, dc = 0, level = 0, i;
        int have_min, have_max, have_dc, have_levels = 0;

        have_min = read_dpm_limit(gpu, wake, SMU_DPM_LIMIT_MIN, clk, &min, err, sizeof(err)) == 0;
        have_max = read_dpm_limit(gpu, wake, SMU_DPM_LIMIT_MAX, clk, &max, err, sizeof(err)) == 0;
        have_dc = read_dpm_limit(gpu, wake, SMU_DPM_LIMIT_DC_MAX, clk, &dc, err, sizeof(err)) == 0;
        if (!have_min || !have_max) {
            printf("%-10s (clk %2u): unavailable\n", names[clk], clk);
            continue;
        }
        printf("%-10s (clk %2u): min=%u max=%u dc_max=%s", names[clk], clk, min, max,
               have_dc ? "" : "unknown");
        if (have_dc)
            printf("%u", dc);
        fputs(" levels=[", stdout);
        for (i = 0; i < 32; i++) {
            if (read_dpm_level(gpu, wake, clk, i, &level, err, sizeof(err)) != 0)
                break;
            printf("%s%u", i ? " " : "", level);
            have_levels = 1;
        }
        puts(have_levels ? "]" : "] (levels unavailable)");
    }
}

static int parse_mw(const char *s, uint32_t *mw)
{
    char *end = NULL;
    unsigned long v;
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno || !s[0] || *end || s[0] == '-')
        return -1;
    *mw = (uint32_t)v;
    return 0;
}

static int option_value(int argc, char **argv, int *index, const char *arg,
                        const char *name, const char **value)
{
    size_t len = strlen(name);

    if (!strcmp(arg, name)) {
        *value = *index + 1 < argc ? argv[++*index] : NULL;
        return 1;
    }
    if (!strncmp(arg, name, len) && arg[len] == '=') {
        *value = arg + len + 1;
        return 1;
    }
    return 0;
}

static int is_unsupported_limit(const char *arg)
{
    static const char *const names[] = {
        "--tdc-limit", "--vrm-current", "--vrmsoc-current",
        "--edc-limit", "--vrmmax-current", "--vrmsocmax-current", NULL
    };
    size_t i;
    for (i = 0; names[i]; i++) {
        size_t n = strlen(names[i]);
        if (!strncmp(arg, names[i], n) && (arg[n] == '\0' || arg[n] == '=')) {
            fprintf(stderr, "%s: not supported on RDNA3\n", names[i]);
            return 1;
        }
    }
    return 0;
}

static int read_version(struct gpu *gpu, struct gpu_wake *wake,
                        uint32_t *version, char *err, size_t errlen)
{
    int attempt;
    for (attempt = 0; attempt < 8; attempt++) {
        if (wake)
            gpu_wake_touch(wake);
        if (smu_get_version(gpu, version, err, errlen) == 0)
            return 0;
        Sleep(10);
    }
    return -1;
}

static int read_if_version(struct gpu *gpu, struct gpu_wake *wake,
                           uint32_t *version, char *err, size_t errlen)
{
    int attempt;
    for (attempt = 0; attempt < 8; attempt++) {
        if (wake)
            gpu_wake_touch(wake);
        if (smu_get_driver_if_version(gpu, version, err, errlen) == 0)
            return 0;
        Sleep(10);
    }
    return -1;
}

static int read_features(struct gpu *gpu, struct gpu_wake *wake,
                         uint32_t *low, uint32_t *high, char *err, size_t errlen)
{
    int attempt;
    for (attempt = 0; attempt < 8; attempt++) {
        if (wake)
            gpu_wake_touch(wake);
        if (smu_get_running_features(gpu, low, high, err, errlen) == 0)
            return 0;
        Sleep(10);
    }
    return -1;
}

static int read_ppt(struct gpu *gpu, struct gpu_wake *wake,
                    uint32_t *watts, char *err, size_t errlen)
{
    int attempt;
    for (attempt = 0; attempt < 10; attempt++) {
        if (wake)
            gpu_wake_touch(wake);
        if (smu_get_ppt_watts(gpu, watts, err, errlen) == 0)
            return 0;
        Sleep(15);
    }
    return -1;
}

static int confirm_ppt(struct gpu *gpu, struct gpu_wake *wake, uint32_t wanted,
                       uint32_t *last, int needed, char *err, size_t errlen)
{
    int confirmed = 0, attempt;
    for (attempt = 0; attempt < 24 && confirmed < needed; attempt++) {
        if (wake)
            gpu_wake_touch(wake);
        Sleep(15);
        if (smu_get_ppt_watts(gpu, last, err, errlen) == 0 && *last == wanted)
            confirmed++;
        else
            confirmed = 0;
    }
    return confirmed >= needed ? 0 : -1;
}

static int restore_ppt(struct gpu *gpu, struct gpu_wake *wake, uint32_t watts,
                       char *err, size_t errlen)
{
    uint32_t after = 0;
    int attempt;
    for (attempt = 0; attempt < 3; attempt++) {
        if (smu_set_ppt_watts(gpu, watts, err, errlen) == 0 &&
            confirm_ppt(gpu, wake, watts, &after, 2, err, errlen) == 0)
            return 0;
    }
    return -1;
}

int main(int argc, char **argv)
{
    char err[256] = "";
    struct gpu *gpu = NULL;
    struct gpu_wake *wake = NULL;
    uint32_t current_w = 0;
    uint32_t target_mw = 0, target_w;
    int want_info = 0, want_set = 0, want_freq_info = 0, want_gfx_max = 0, want_gfx_min = 0;
    uint32_t gfx_max_mhz = 0, gfx_min_mhz = 0;
    int driver_action = 0;
    int i, rc = EXIT_DEVICE;
    uint64_t deadline;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    if (argc == 1) {
        usage(stdout);
        return 0;
    }
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *value;

        if (!strcmp(a, "-p"))
            a = "--ppt-limit";
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(a, "-i") || !strcmp(a, "--info")) {
            want_info = 1;
        } else if (!strcmp(a, "--install-driver")) {
            if (driver_action) {
                fprintf(stderr, "conflicting driver commands\n");
                return EXIT_USAGE;
            }
            driver_action = 1;
        } else if (!strcmp(a, "--uninstall-driver")) {
            if (driver_action) {
                fprintf(stderr, "conflicting driver commands\n");
                return EXIT_USAGE;
            }
            driver_action = 2;
        } else if (!strcmp(a, "--freq-info")) {
            want_freq_info = 1;
        } else if (option_value(argc, argv, &i, a, "--gfx-max", &value)) {
            if (!value || parse_gfx_freq(value, GFXCLK_MAX_AUTO, &gfx_max_mhz) != 0) {
                fprintf(stderr, "invalid --gfx-max value (MHz or auto)\n");
                return EXIT_USAGE;
            }
            want_gfx_max = 1;
        } else if (option_value(argc, argv, &i, a, "--gfx-min", &value)) {
            if (!value || parse_gfx_freq(value, GFXCLK_MIN_AUTO, &gfx_min_mhz) != 0) {
                fprintf(stderr, "invalid --gfx-min value (MHz or auto)\n");
                return EXIT_USAGE;
            }
            want_gfx_min = 1;
        } else if (option_value(argc, argv, &i, a, "--ppt-limit", &value)) {
            if (!value || parse_mw(value, &target_mw) != 0) {
                fprintf(stderr, "invalid --ppt-limit value\n");
                return EXIT_USAGE;
            }
            want_set = 1;
        } else if (is_unsupported_limit(a)) {
            return EXIT_USAGE;
        } else {
            fprintf(stderr, "unknown option: %s\n", a);
            return EXIT_USAGE;
        }
    }

    if (want_info + want_set + want_freq_info + want_gfx_max + want_gfx_min > 1) {
        fprintf(stderr, "only one operation may be specified per invocation\n");
        return EXIT_USAGE;
    }
    if (driver_action) {
        int ok;
        if (want_info || want_set || want_freq_info || want_gfx_max || want_gfx_min) {
            fprintf(stderr, "driver lifecycle commands cannot be combined with other operations\n");
            return EXIT_USAGE;
        }
        if (driver_action == 1) {
            ok = gpu_driver_install(err, sizeof(err)) == 0;
            if (ok)
                printf("InpOut driver installed/started; it will stay running for reuse.\n");
        } else {
            ok = gpu_driver_uninstall(err, sizeof(err)) == 0;
            if (ok)
                printf("%s\n", err[0] ? err : "InpOut driver stopped and removed.");
        }
        if (!ok) {
            fprintf(stderr, "navi33adj: %s\n", err);
            return EXIT_DEVICE;
        }
        return 0;
    }

    if (want_set) {
        if (target_mw < NAVI33_PPT_LIMIT_MIN_MW || target_mw > NAVI33_PPT_LIMIT_MAX_MW) {
            fprintf(stderr, "PPT limit %u mW is outside the supported range %u..%u mW\n",
                    target_mw, NAVI33_PPT_LIMIT_MIN_MW, NAVI33_PPT_LIMIT_MAX_MW);
            return EXIT_USAGE;
        }
        if (target_mw % 1000u) {
            fprintf(stderr, "PPT limit must be a multiple of 1000 mW (SMU unit is 1 W)\n");
            return EXIT_USAGE;
        }
        target_w = target_mw / 1000u;
        if (target_mw > NAVI33_PPT_EASY_SAFE_MW)
            printf("Note: %u W is above the 100 W baseline; use only when "
                   "the card's VBIOS and cooling are rated for it\n", target_w);
    } else if (!want_info && !want_freq_info && !want_gfx_max && !want_gfx_min) {
        usage(stderr);
        return EXIT_USAGE;
    } else {
        target_w = 0;
    }

    if (!(gpu = gpu_open(err, sizeof(err)))) {
        fprintf(stderr, "navi33adj: %s\n", err);
        return EXIT_DEVICE;
    }
    if (gpu_wake_start(&wake, gpu_device_id(gpu)) != 0)
        wake = NULL;

    deadline = GetTickCount64() + 1500;
    for (;;) {
        if (wake)
            gpu_wake_touch(wake);
        if (smu_mailbox_ready(gpu))
            break;
        if (GetTickCount64() >= deadline) {
            fprintf(stderr, "navi33adj: GPU SMU mailbox did not wake "
                    "(keep the discrete GPU active and retry as administrator)\n");
            goto done;
        }
        Sleep(10);
    }

    if (want_info || want_set) {
        uint32_t version = 0, if_version = 0, feat_low = 0, feat_high = 0;
        uint32_t pci;
        int have_if, have_feat;

        if (read_version(gpu, wake, &version, err, sizeof(err)) != 0 ||
            read_ppt(gpu, wake, &current_w, err, sizeof(err)) != 0) {
            fprintf(stderr, "navi33adj: %s\n", err);
            rc = EXIT_SMU;
            goto done;
        }
        have_if = read_if_version(gpu, wake, &if_version, err, sizeof(err)) == 0;
        have_feat = read_features(gpu, wake, &feat_low, &feat_high, err, sizeof(err)) == 0;

        pci = gpu_pci_address(gpu);
        printf("Device: 1002:%04x rev %02x, PCI %02x:%02x.%x, BAR5 0x%llx\n",
               gpu_device_id(gpu), gpu_revision(gpu),
               (pci >> 8) & 0xff, (pci >> 3) & 0x1f, pci & 7,
               (unsigned long long)gpu_bar5(gpu));
        printf("GPU backend: %s\n", gpu_backend_name(gpu));
        printf("SMU firmware: 0x%08x\n", version);
        if (have_if)
            printf("SMU driver interface: 0x%08x\n", if_version);
        else
            printf("SMU driver interface: unavailable\n");
        if (have_feat) {
            printf("SMU running features: low=0x%08x high=0x%08x\n", feat_low, feat_high);
            printf("SMU features (interface 0x35 names): DPM_GFXCLK=%u DPM_UCLK=%u THROTTLERS=%u "
                   "SMARTSHIFT=%u ACDC=%u FAN_CONTROL=%u GFX_EDC=%u EDC_PWRBRK=%u\n",
                   (feat_low >> 1) & 1u, (feat_low >> 3) & 1u,
                   (feat_low >> 24) & 1u, (feat_low >> 25) & 1u,
                   (feat_low >> 27) & 1u, (feat_low >> 30) & 1u,
                   (feat_high >> (42 - 32)) & 1u, (feat_high >> (50 - 32)) & 1u);
        } else {
            printf("SMU running features: unavailable\n");
        }
        printf("PPT limit: %u mW (%u W)\n", current_w * 1000u, current_w);
        printf("Configurable PPT range: %u..%u mW (%u..%u W)\n",
               NAVI33_PPT_LIMIT_MIN_MW, NAVI33_PPT_LIMIT_MAX_MW,
               NAVI33_PPT_LIMIT_MIN_MW / 1000u, NAVI33_PPT_LIMIT_MAX_MW / 1000u);
        printf("Note: above %u W depends on rated VBIOS and cooling.\n",
               NAVI33_PPT_EASY_SAFE_MW / 1000u);
    }
    if (want_freq_info)
        print_dpm_info(gpu, wake);
    if (want_gfx_max || want_gfx_min) {
        int set_min = want_gfx_min;
        uint32_t mhz = set_min ? gfx_min_mhz : gfx_max_mhz;
        uint32_t auto_value = set_min ? GFXCLK_MIN_AUTO : GFXCLK_MAX_AUTO;
        const char *limit_name = set_min ? "min" : "max";
        const char *option_name = set_min ? "--gfx-min=auto" : "--gfx-max=auto";
        uint32_t min = 0, max = 0;
        int smu_rc;

        if (mhz != auto_value) {
            if (read_dpm_limit(gpu, wake, SMU_DPM_LIMIT_MIN, 0, &min, err, sizeof(err)) != 0 ||
                read_dpm_limit(gpu, wake, SMU_DPM_LIMIT_MAX, 0, &max, err, sizeof(err)) != 0) {
                fprintf(stderr, "navi33adj: cannot read GFXCLK DPM range: %s\n", err);
                rc = EXIT_SMU;
                goto done;
            }
            if (mhz < min || mhz > max) {
                fprintf(stderr, "GFXCLK soft %s %u MHz is outside the DPM range %u..%u MHz\n",
                        limit_name, mhz, min, max);
                rc = EXIT_USAGE;
                goto done;
            }
        }
        smu_rc = set_min ? smu_set_soft_min(gpu, 0, mhz, err, sizeof(err))
                         : smu_set_soft_max(gpu, 0, mhz, err, sizeof(err));
        if (smu_rc != 0) {
            fprintf(stderr, "navi33adj: %s\n", err);
            rc = EXIT_SMU;
            goto done;
        }
        if (mhz == auto_value)
            printf("Restored GFXCLK soft %s to firmware automatic (SMU accepted).\n", limit_name);
        else
            printf("Set GFXCLK soft %s to %u MHz (SMU accepted; DPM range %u..%u MHz).\n",
                   limit_name, mhz, min, max);
        printf("Soft limits are volatile; use `%s` to restore automatic.\n", option_name);
    }
    rc = 0;

    if (want_set && target_w != current_w) {
        uint32_t got = 0;

        if (smu_set_ppt_watts(gpu, target_w, err, sizeof(err)) != 0) {
            int restored = restore_ppt(gpu, wake, current_w, err, sizeof(err)) == 0;

            fprintf(stderr, "navi33adj: %s; restore to %u W %s\n", err, current_w,
                    restored ? "verified" : "FAILED");
            rc = EXIT_SMU;
            goto done;
        }
        if (confirm_ppt(gpu, wake, target_w, &got, 3, err, sizeof(err)) != 0) {
            int restored = restore_ppt(gpu, wake, current_w, err, sizeof(err)) == 0;

            fprintf(stderr, "navi33adj: PPT verification failed (wanted %u W, last read %u W); "
                    "restore to %u W %s\n", target_w, got, current_w,
                    restored ? "verified" : "FAILED");
            rc = EXIT_VERIFY;
            goto done;
        }
        printf("Set PPT limit to %u mW (%u W); verified by 3 consecutive readbacks.\n",
               target_mw, target_w);
    } else if (want_set) {
        printf("PPT limit already %u mW (%u W); no write needed.\n", target_mw, target_w);
    }

done:
    gpu_wake_stop(wake);
    gpu_close(gpu);
    return rc;
}
