// SPDX-License-Identifier: LGPL-3.0-or-later
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsvc.h>
#include <sddl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "gpu.h"
#include "log.h"
#include "smu.h"

#define SERVICE_NAME "NQGuard"
#define PIPE_NAME "\\\\.\\pipe\\NQGuardControl"
#define EXPECTED_DEVICE_ID 0x7480u

#define CLOCKS_INTERVAL_MS 5000ULL
#define POWER_INTERVAL_MS 60000ULL
#define RETRY_INTERVAL_MAX_MS 60000ULL
#define TRIM_INTERVAL_MS 60000ULL
#define MODE_SWITCH_COOLDOWN_MS 300ULL
#define STOP_WAIT_HINT_MS 120000u
#define RESTORE_PPT_MW 80000u
#define RESTORE_BUDGET_MS 20000ULL
#define RESTORE_CLOCK_ATTEMPTS 2

static struct nqguard_config g_cfg;
static int g_cfg_loaded;
static char g_cfg_last_error[256];
static int g_active_mode;
static int g_clocks_state = -1;
static int g_power_state = -1;
static int g_status_ppt_mw;
static int g_status_clocks_ok;
static int g_status_power_ok;
static char g_last_failure[256];

static CRITICAL_SECTION g_state_lock;
static HANDLE g_stop_event;
static HANDLE g_resume_event;
static HANDLE g_cmd_event;
static HANDLE g_cmd_done;
static HANDLE g_pipe_thread;
static LONG g_pending_action;
static LONG g_pending_id;
static LONG g_cmd_next_id;
static LONG g_cmd_completed_id;
static char g_reply[512];
static ULONGLONG g_last_switch_tick;

static int g_backend_logged;

static void StateLock(void) { EnterCriticalSection(&g_state_lock); }
static void StateUnlock(void) { LeaveCriticalSection(&g_state_lock); }

static int StopRequested(void)
{
    return g_stop_event && WaitForSingleObject(g_stop_event, 0) == WAIT_OBJECT_0;
}

static void ConfigError(const char *msg)
{
    if (strcmp(g_cfg_last_error, msg) != 0) {
        Logf("config: INVALID (%s); keeping previous values", msg);
        strncpy(g_cfg_last_error, msg, sizeof(g_cfg_last_error) - 1);
        g_cfg_last_error[sizeof(g_cfg_last_error) - 1] = '\0';
    }
}

static void ReportFailure(const char *where, const char *msg)
{
    if (strcmp(g_last_failure, msg) != 0) {
        Logf("%s: FAILED (%s)", where, msg);
        strncpy(g_last_failure, msg, sizeof(g_last_failure) - 1);
        g_last_failure[sizeof(g_last_failure) - 1] = '\0';
    }
}

static void LogConfig(const struct nqguard_config *cfg)
{
    char minbuf[16];

    if (cfg->gfx_min_mhz == NQGUARD_GFX_AUTO)
        strcpy(minbuf, "auto");
    else
        snprintf(minbuf, sizeof(minbuf), "%u", cfg->gfx_min_mhz);
    Logf("config: start_mode=%d gfx_min=%s; mode1=%s %u MHz %u mW; "
         "mode2=%s %u MHz %u mW; mode3=%s %u MHz %u mW; log_enabled=%d",
         cfg->start_mode, minbuf,
         cfg->modes[0].name, cfg->modes[0].gfx_max_mhz, cfg->modes[0].ppt_limit_mw,
         cfg->modes[1].name, cfg->modes[1].gfx_max_mhz, cfg->modes[1].ppt_limit_mw,
         cfg->modes[2].name, cfg->modes[2].gfx_max_mhz, cfg->modes[2].ppt_limit_mw,
         cfg->log_enabled);
}

static int ReloadConfig(uint32_t hw_min, uint32_t hw_max, int *changed)
{
    struct nqguard_config nc;
    char err[256] = "";
    int had_error;

    *changed = 0;
    if (!g_cfg_loaded)
        ConfigEnsureFile();
    if (!ConfigLoad(&nc, hw_min, hw_max, err, sizeof(err))) {
        ConfigError(err);
        return 0;
    }
    LogSetFileEnabled(nc.log_enabled);
    had_error = g_cfg_last_error[0] != '\0';
    g_cfg_last_error[0] = '\0';
    if (had_error)
        Logf("config: OK (valid values restored)");
    if (!g_cfg_loaded || memcmp(&nc, &g_cfg, sizeof(nc)) != 0) {
        int first = !g_cfg_loaded;

        g_cfg = nc;
        g_cfg_loaded = 1;
        *changed = 1;
        if (first) {
            g_active_mode = g_cfg.start_mode - 1;
            g_clocks_state = -1;
            g_power_state = -1;
        }
        LogConfig(&g_cfg);
    }
    return 1;
}

static int WaitMailbox(struct gpu *gpu, struct gpu_wake *wake)
{
    ULONGLONG deadline = GetTickCount64() + 1800;

    for (;;) {
        if (wake)
            gpu_wake_touch(wake);
        if (smu_mailbox_ready(gpu))
            return 0;
        if (GetTickCount64() >= deadline)
            return -1;
        Sleep(10);
    }
}

static int ReadHwRange(struct gpu *gpu, struct gpu_wake *wake, uint32_t *out_min,
                       uint32_t *out_max, char *err, size_t errsz)
{
    int attempt;
    uint32_t last_min = 0, last_max = 0;

    for (attempt = 0; attempt < 25; attempt++) {
        char e1[128] = "", e2[128] = "";

        if (StopRequested()) {
            snprintf(err, errsz, "service stopping");
            return -1;
        }
        uint32_t mn = 0, mx = 0;
        int r1, r2;

        if (wake)
            gpu_wake_touch(wake);
        r1 = smu_get_dpm_limit(gpu, SMU_DPM_LIMIT_MIN, 0, &mn, e1, sizeof(e1));
        r2 = smu_get_dpm_limit(gpu, SMU_DPM_LIMIT_MAX, 0, &mx, e2, sizeof(e2));
        if (r1 != 0 || r2 != 0) {
            snprintf(err, errsz, "%s", r1 ? e1 : e2);
        } else if (mn >= 100 && mx >= mn && mx <= 5000) {
            *out_min = mn;
            *out_max = mx;
            return 0;
        } else {
            last_min = mn;
            last_max = mx;
        }
        Sleep(15);
    }
    snprintf(err, errsz, "invalid GFXCLK DPM range %u..%u", last_min, last_max);
    return -1;
}

static int ApplyClocks(struct gpu *gpu, struct gpu_wake *wake, int announce)
{
    char err[256] = "";
    uint32_t mn = g_cfg.gfx_min_mhz;
    uint32_t mx = g_cfg.modes[g_active_mode].gfx_max_mhz;
    int ok = 1;

    if (wake)
        gpu_wake_touch(wake);
    if (smu_set_soft_max(gpu, 0, mx, err, sizeof(err)) != 0)
        ok = 0;
    if (wake)
        gpu_wake_touch(wake);
    if (smu_set_soft_min(gpu, 0, mn, err, sizeof(err)) != 0)
        ok = 0;
    if (ok) {
        int prev = g_clocks_state;

        g_clocks_state = 1;
        g_last_failure[0] = '\0';
        if (prev != 1 || announce || g_cfg.log_enabled) {
            char minbuf[16];

            if (mn == NQGUARD_GFX_AUTO)
                strcpy(minbuf, "auto");
            else
                snprintf(minbuf, sizeof(minbuf), "%u", mn);
            Logf("clocks: enforced GFXCLK min=%s max=%u MHz (SMU accepted)", minbuf, mx);
        }
        StateLock();
        g_status_clocks_ok = 1;
        StateUnlock();
        return 1;
    }
    if (g_clocks_state != 0 || announce)
        Logf("clocks: FAILED (%s)", err);
    g_clocks_state = 0;
    StateLock();
    g_status_clocks_ok = 0;
    StateUnlock();
    return 0;
}

static int ReadPptRetry(struct gpu *gpu, struct gpu_wake *wake, uint32_t *watts,
                       char *err, size_t errlen, int honor_stop, int attempts)
{
    int attempt;

    for (attempt = 0; attempt < attempts; attempt++) {
        if (honor_stop && StopRequested())
            return -1;
        if (wake)
            gpu_wake_touch(wake);
        if (smu_get_ppt_watts(gpu, watts, err, errlen) == 0)
            return 0;
        Sleep(25);
    }
    return -1;
}

static int ApplyPower(struct gpu *gpu, struct gpu_wake *wake, int announce)
{
    char err[256] = "";
    char read_err[256] = "";
    uint32_t target_w = g_cfg.modes[g_active_mode].ppt_limit_mw / 1000u;
    uint32_t before = 0, cur = 0;
    int have_before, confirmed, attempt;

    if (wake)
        gpu_wake_touch(wake);
    have_before = ReadPptRetry(gpu, wake, &before, read_err, sizeof(read_err), 1, 32) == 0;
    if (StopRequested())
        return 0;
    if (have_before && before == target_w) {
        int prev = g_power_state;

        g_power_state = 1;
        StateLock();
        g_status_power_ok = 1;
        g_status_ppt_mw = (int)(before * 1000u);
        StateUnlock();
        if (prev != 1 || announce)
            Logf("power: PPT %u W verified", before);
        return 1;
    }
    if (smu_set_ppt_watts(gpu, target_w, err, sizeof(err)) != 0) {
        if (have_before)
            Logf("power: FAILED set PPT %u -> %u W (%s)", before, target_w, err);
        else
            Logf("power: FAILED set PPT target %u W after read error (%s): %s",
                 target_w, read_err, err);
        g_power_state = 0;
        StateLock();
        g_status_power_ok = 0;
        g_status_ppt_mw = have_before ? (int)(before * 1000u) : 0;
        StateUnlock();
        return 0;
    }
    confirmed = 0;
    cur = 0;
    for (attempt = 0; attempt < 32 && confirmed < 3; attempt++) {
        if (StopRequested())
            break;
        if (wake)
            gpu_wake_touch(wake);
        Sleep(20);
        if (smu_get_ppt_watts(gpu, &cur, err, sizeof(err)) == 0 && cur == target_w)
            confirmed++;
        else
            confirmed = 0;
    }
    g_power_state = confirmed >= 3 ? 1 : 0;
    StateLock();
    g_status_power_ok = g_power_state;
    g_status_ppt_mw = (int)(cur * 1000u);
    StateUnlock();
    if (g_power_state == 1) {
        if (have_before)
            Logf("power: corrected PPT %u -> %u W (verified by 3 readbacks)", before, cur);
        else
            Logf("power: wrote target PPT %u W after a transient read failure (%s); verified by 3 readbacks",
                 cur, read_err);
        return 1;
    }
    Logf("power: FAILED verify PPT target %u W (last read %u W)", target_w, cur);
    return 0;
}

static void BuildReply(void)
{
    struct nqguard_config cfg;
    int mode;
    uint32_t gfx_min;
    int ppt_read;
    int clocks_ok, power_ok;
    char minbuf[24];
    char reply[512];

    StateLock();
    if (g_cfg_loaded) {
        cfg = g_cfg;
        mode = g_active_mode;
    } else {
        ConfigDefaults(&cfg);
        mode = cfg.start_mode - 1;
    }
    gfx_min = cfg.gfx_min_mhz;
    ppt_read = g_status_ppt_mw;
    clocks_ok = g_status_clocks_ok;
    power_ok = g_status_power_ok;
    StateUnlock();
    if (gfx_min == NQGUARD_GFX_AUTO)
        strcpy(minbuf, "auto");
    else
        snprintf(minbuf, sizeof(minbuf), "%u", gfx_min);
    snprintf(reply, sizeof(reply),
             "OK mode=%d count=%d name=%s ppt_mw=%u gfx_min=%s gfx_max=%u "
             "ppt_read_mw=%d clocks=%s power=%s\n",
             mode + 1, NQGUARD_MODE_COUNT, cfg.modes[mode].name,
             cfg.modes[mode].ppt_limit_mw, minbuf, cfg.modes[mode].gfx_max_mhz,
             ppt_read, clocks_ok ? "ok" : "fail", power_ok ? "ok" : "fail");
    StateLock();
    strncpy(g_reply, reply, sizeof(g_reply) - 1);
    g_reply[sizeof(g_reply) - 1] = '\0';
    StateUnlock();
}

static int ReadReply(char *out, size_t outsz)
{
    StateLock();
    snprintf(out, outsz, "%s", g_reply);
    StateUnlock();
    return 0;
}

static int ApplyFull(int want_clocks, int want_power, int cycle_mode, int *did_power)
{
    char err[256] = "";
    struct gpu *gpu = NULL;
    struct gpu_wake *wake = NULL;
    uint32_t hw_min = 0, hw_max = 0;
    int cfg_changed = 0;
    int ok = 0;

    *did_power = 0;
    gpu = gpu_open(err, sizeof(err));
    if (!gpu) {
        ReportFailure("device", err);
        StateLock();
        g_status_clocks_ok = 0;
        g_status_power_ok = 0;
        StateUnlock();
        return 0;
    }
    if (gpu_device_id(gpu) != EXPECTED_DEVICE_ID) {
        snprintf(err, sizeof(err), "found 1002:%04x, expected RX 7600M XT 1002:7480",
                 gpu_device_id(gpu));
        ReportFailure("device", err);
        goto done_status;
    }
    if (gpu_wake_start(&wake, gpu_device_id(gpu)) != 0)
        wake = NULL;
    if (WaitMailbox(gpu, wake) != 0) {
        ReportFailure("device", "SMU mailbox did not wake");
        goto done_status;
    }
    if (ReadHwRange(gpu, wake, &hw_min, &hw_max, err, sizeof(err)) != 0) {
        ReportFailure("clocks", err);
        goto done_status;
    }
    if (!ReloadConfig(hw_min, hw_max, &cfg_changed)) {
        if (!g_cfg_loaded) {
            StateLock();
            g_status_clocks_ok = 0;
            g_status_power_ok = 0;
            StateUnlock();
            goto done_close;
        }
    } else if (cfg_changed) {
        want_clocks = 1;
        want_power = 1;
    }
    if (!g_backend_logged) {
        Logf("device: backend=%s", gpu_backend_name(gpu));
        g_backend_logged = 1;
    }
    g_last_failure[0] = '\0';
    if (cycle_mode) {
        g_active_mode = (g_active_mode + 1) % NQGUARD_MODE_COUNT;
        Logf("mode: switched to %s (mode %d/%d)",
             g_cfg.modes[g_active_mode].name, g_active_mode + 1, NQGUARD_MODE_COUNT);
        want_clocks = 1;
        want_power = 1;
        cfg_changed = 1;
    }
    ok = 1;
    if (want_clocks) {
        int clocks_ok = ApplyClocks(gpu, wake, cfg_changed);

        ok = clocks_ok && ok;
    }
    if (want_power) {
        int power_ok = ApplyPower(gpu, wake, cfg_changed);

        *did_power = 1;
        ok = power_ok && ok;
    }
    goto done_close;

done_status:
    StateLock();
    g_status_clocks_ok = 0;
    g_status_power_ok = 0;
    StateUnlock();
done_close:
    gpu_wake_stop(wake);
    gpu_close(gpu);
    return ok;
}

static int PipeExchange(LONG action, char *reply, size_t replysz)
{
    LONG id = InterlockedIncrement(&g_cmd_next_id);
    HANDLE waits[2];

    if (!g_cmd_done || !g_cmd_event || !g_stop_event)
        return -1;
    StateLock();
    if (g_pending_action != 0) {
        StateUnlock();
        return -1;
    }
    g_pending_action = action;
    g_pending_id = id;
    g_cmd_completed_id = 0;
    StateUnlock();
    SetEvent(g_cmd_event);

    waits[0] = g_cmd_done;
    waits[1] = g_stop_event;
    for (;;) {
        StateLock();
        if (g_cmd_completed_id == id) {
            snprintf(reply, replysz, "%s", g_reply);
            StateUnlock();
            return 0;
        }
        StateUnlock();
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
            return -1;
    }
}

static DWORD WINAPI PipeThread(LPVOID unused)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    SECURITY_ATTRIBUTES sa;
    ULONG sd_len = 0;
    int first = 1;

    (void)unused;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    if (ConvertStringSecurityDescriptorToSecurityDescriptorA(
            "D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;IU)", SDDL_REVISION_1, &sd, &sd_len)) {
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
    }
    for (;;) {
        HANDLE pipe;
        char req[64];
        char reply[512];
        DWORD got = 0, sent = 0;
        BOOL connected;

        if (WaitForSingleObject(g_stop_event, 0) == WAIT_OBJECT_0)
            break;
        pipe = CreateNamedPipeA(PIPE_NAME, PIPE_ACCESS_DUPLEX,
                                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
                                    PIPE_REJECT_REMOTE_CLIENTS,
                                1, 1024, 1024, 0, sd ? &sa : NULL);
        if (pipe == INVALID_HANDLE_VALUE) {
            if (sd && first)
                Logf("pipe: CreateNamedPipe failed (%lu)", GetLastError());
            first = 0;
            Sleep(100);
            continue;
        }
        connected = ConnectNamedPipe(pipe, NULL) ? TRUE
                                                 : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (!connected || WaitForSingleObject(g_stop_event, 0) == WAIT_OBJECT_0) {
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            continue;
        }
        {
            ULONGLONG data_deadline = GetTickCount64() + 2000;
            BOOL have_data = FALSE;

            while (GetTickCount64() < data_deadline) {
                DWORD avail = 0;

                if (WaitForSingleObject(g_stop_event, 0) == WAIT_OBJECT_0)
                    break;
                if (!PeekNamedPipe(pipe, NULL, 0, NULL, &avail, NULL))
                    break;
                if (avail > 0) {
                    have_data = TRUE;
                    break;
                }
                Sleep(10);
            }
            if (!have_data || WaitForSingleObject(g_stop_event, 0) == WAIT_OBJECT_0) {
                DisconnectNamedPipe(pipe);
                CloseHandle(pipe);
                continue;
            }
        }
        if (!ReadFile(pipe, req, sizeof(req) - 1, &got, NULL)) {
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            continue;
        }
        req[got] = '\0';
        while (got > 0 && (req[got - 1] == '\r' || req[got - 1] == '\n' ||
                           req[got - 1] == ' ' || req[got - 1] == '\t'))
            req[--got] = '\0';
        if (!_stricmp(req, "GET")) {
            if (PipeExchange(1, reply, sizeof(reply)) != 0)
                strcpy(reply, "ERR busy\n");
        } else if (!_stricmp(req, "NEXT")) {
            if (PipeExchange(2, reply, sizeof(reply)) != 0)
                strcpy(reply, "ERR busy\n");
        } else {
            strcpy(reply, "ERR unknown\n");
        }
        WriteFile(pipe, reply, (DWORD)strlen(reply), &sent, NULL);
        FlushFileBuffers(pipe);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    if (sd)
        LocalFree(sd);
    return 0;
}

static int StartPipeServer(void)
{
    g_pipe_thread = CreateThread(NULL, 0, PipeThread, NULL, 0, NULL);
    return g_pipe_thread ? 0 : -1;
}

static int StopPipeServer(void)
{
    HANDLE h;
    DWORD wait;
    int i;

    if (g_pipe_thread) {
        (void)CancelSynchronousIo(g_pipe_thread);
        for (i = 0; i < 5; i++) {
            h = CreateFileA(PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
                break;
            }
            Sleep(40);
        }
        wait = WaitForSingleObject(g_pipe_thread, 6000);
        if (wait == WAIT_OBJECT_0) {
            CloseHandle(g_pipe_thread);
            g_pipe_thread = NULL;
            return 1;
        }
        /* Do not close events the worker may still be using; process exit reclaims all handles. */
        Logf("pipe: worker did not stop before timeout (%lu)", wait);
        return 0;
    }
    return 1;
}

static int CreateRuntimeEvents(void)
{
    g_stop_event = CreateEvent(NULL, TRUE, FALSE, NULL);
    g_resume_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    g_cmd_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    g_cmd_done = CreateEvent(NULL, FALSE, FALSE, NULL);
    return g_stop_event && g_resume_event && g_cmd_event && g_cmd_done ? 0 : -1;
}

static void CloseRuntimeEvents(void)
{
    if (g_stop_event) { CloseHandle(g_stop_event); g_stop_event = NULL; }
    if (g_resume_event) { CloseHandle(g_resume_event); g_resume_event = NULL; }
    if (g_cmd_event) { CloseHandle(g_cmd_event); g_cmd_event = NULL; }
    if (g_cmd_done) { CloseHandle(g_cmd_done); g_cmd_done = NULL; }
}

static int RestoreDefaults(void)
{
    char err[256] = "";
    struct gpu *gpu = NULL;
    struct gpu_wake *wake = NULL;
    uint32_t cur = 0, after = 0;
    int ok = 1;
    ULONGLONG deadline = GetTickCount64() + RESTORE_BUDGET_MS;

    if ((gpu = gpu_open(err, sizeof(err))) == NULL) {
        Logf("restore: FAILED open device (%s)", err);
        return 0;
    }
    if (gpu_device_id(gpu) != EXPECTED_DEVICE_ID) {
        Logf("restore: skipped, device is no longer RX 7600M XT");
        gpu_close(gpu);
        return 0;
    }
    if (gpu_wake_start(&wake, gpu_device_id(gpu)) != 0)
        wake = NULL;
    if (WaitMailbox(gpu, wake) != 0) {
        Logf("restore: FAILED SMU mailbox did not wake");
        goto done;
    }
    if (GetTickCount64() >= deadline) {
        Logf("restore: FAILED time budget exhausted after opening device");
        ok = 0;
        goto done;
    }
    {
        char err_min[256] = "";
        char err_max[256] = "";
        int min_ok = 0, max_ok = 0, i;

        for (i = 0; i < RESTORE_CLOCK_ATTEMPTS && !min_ok && GetTickCount64() < deadline; i++) {
            if (wake)
                gpu_wake_touch(wake);
            if (smu_set_soft_min(gpu, 0, NQGUARD_GFX_AUTO, err_min, sizeof(err_min)) == 0)
                min_ok = 1;
            else
                Sleep(25);
        }
        for (i = 0; i < RESTORE_CLOCK_ATTEMPTS && !max_ok && GetTickCount64() < deadline; i++) {
            if (wake)
                gpu_wake_touch(wake);
            if (smu_set_soft_max(gpu, 0, NQGUARD_GFX_AUTO_VALUE, err_max, sizeof(err_max)) == 0)
                max_ok = 1;
            else
                Sleep(25);
        }
        if (!min_ok || !max_ok) {
            Logf("restore: FAILED clocks (min=%s, max=%s)",
                 min_ok ? "ok" : err_min, max_ok ? "ok" : err_max);
            ok = 0;
        }
    }
    if (GetTickCount64() >= deadline) {
        Logf("restore: FAILED time budget exhausted before reading PPT");
        ok = 0;
    } else if (ReadPptRetry(gpu, wake, &cur, err, sizeof(err), 0, 1) != 0) {
        Logf("restore: FAILED read PPT (%s)", err);
        ok = 0;
    } else if (cur != RESTORE_PPT_MW / 1000u &&
               smu_set_ppt_watts(gpu, RESTORE_PPT_MW / 1000u, err, sizeof(err)) != 0) {
        Logf("restore: FAILED set PPT %u W (%s)", RESTORE_PPT_MW / 1000u, err);
        ok = 0;
    } else {
        int i, stable = 0;

        for (i = 0; i < 32 && stable < 3 && GetTickCount64() < deadline; i++) {
            if (wake)
                gpu_wake_touch(wake);
            Sleep(20);
            if (smu_get_ppt_watts(gpu, &after, err, sizeof(err)) == 0 &&
                after == RESTORE_PPT_MW / 1000u)
                stable++;
            else
                stable = 0;
        }
        if (stable < 3) {
            Logf("restore: FAILED verify PPT %u W (last %u W, budget %s)",
                 RESTORE_PPT_MW / 1000u, after,
                 GetTickCount64() >= deadline ? "exhausted" : "available");
            ok = 0;
        }
    }
    if (ok)
        Logf("restore: GFXCLK soft min/max=auto, PPT=%u W verified", RESTORE_PPT_MW / 1000u);
    else
        Logf("restore: completed with errors");
done:
    gpu_wake_stop(wake);
    gpu_close(gpu);
    return ok;
}

static ULONGLONG RetryDelay(uint32_t base_ms, unsigned failures)
{
    ULONGLONG delay = base_ms;

    while (failures > 0 && delay < RETRY_INTERVAL_MAX_MS) {
        delay *= 2;
        if (delay > RETRY_INTERVAL_MAX_MS)
            delay = RETRY_INTERVAL_MAX_MS;
        failures--;
    }
    return delay;
}

static void GuardLoop(void)
{
    ULONGLONG next_clocks = 0, next_power = 0, next_trim = 0;
    unsigned clock_failures = 0, power_failures = 0;

    for (;;) {
        if (StopRequested())
            break;
        ULONGLONG now = GetTickCount64();
        LONG action;
        LONG req_id = 0;
        int clocks_due = now >= next_clocks;
        int power_due = now >= next_power;
        int trim_due = now >= next_trim;
        int did_power = 0;

        StateLock();
        action = g_pending_action;
        if (action) {
            req_id = g_pending_id;
            g_pending_action = 0;
            g_pending_id = 0;
        }
        StateUnlock();

        if (action == 2 && g_last_switch_tick != 0 &&
            now - g_last_switch_tick < MODE_SWITCH_COOLDOWN_MS) {
            unsigned long long remain = MODE_SWITCH_COOLDOWN_MS - (now - g_last_switch_tick);

            StateLock();
            snprintf(g_reply, sizeof(g_reply), "ERR cooldown retry_ms=%llu\n", remain);
            g_cmd_completed_id = req_id;
            StateUnlock();
            if (g_cmd_done)
                SetEvent(g_cmd_done);
            action = 0;
            req_id = 0;
        }
        if (action == 2) {
            g_last_switch_tick = now;
            clocks_due = 1;
            power_due = 1;
            clock_failures = 0;
            power_failures = 0;
        }
        if (clocks_due || power_due) {
            int clocks_ok, power_ok;
            ULONGLONG done;

            (void)ApplyFull(clocks_due, power_due, action == 2, &did_power);
            done = GetTickCount64();
            StateLock();
            clocks_ok = g_status_clocks_ok;
            power_ok = g_status_power_ok;
            StateUnlock();
            if (clocks_due || action == 2) {
                if (clocks_ok) {
                    clock_failures = 0;
                } else if (clock_failures < 8) {
                    clock_failures++;
                }
                next_clocks = done + RetryDelay(CLOCKS_INTERVAL_MS, clock_failures);
            }
            if (power_due || did_power || action == 2) {
                if (power_ok) {
                    power_failures = 0;
                } else if (power_failures < 8) {
                    power_failures++;
                }
                next_power = done + RetryDelay(POWER_INTERVAL_MS, power_failures);
            }
        }
        if (action == 1 || action == 2) {
            BuildReply();
            StateLock();
            g_cmd_completed_id = req_id;
            StateUnlock();
            if (g_cmd_done)
                SetEvent(g_cmd_done);
        }
        if (trim_due) {
            SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
            next_trim = GetTickCount64() + TRIM_INTERVAL_MS;
        }
        now = GetTickCount64();
        {
            ULONGLONG next = next_clocks < next_power ? next_clocks : next_power;
            HANDLE events[3];
            DWORD timeout, w;

            if (next_trim < next)
                next = next_trim;
            timeout = next > now ? (DWORD)(next - now) : 0;
            events[0] = g_stop_event;
            events[1] = g_resume_event;
            events[2] = g_cmd_event;
            w = WaitForMultipleObjects(3, events, FALSE, timeout);
            if (w == WAIT_OBJECT_0)
                break;
            if (w == WAIT_OBJECT_0 + 1) {
                Logf("resume event: reapplying");
                next_clocks = 0;
                next_power = 0;
                clock_failures = 0;
                power_failures = 0;
            } else if (w == WAIT_FAILED) {
                Logf("wait failed: %lu", GetLastError());
                Sleep(1000);
            }
        }
    }
    StateLock();
    if (g_pending_action != 0) {
        snprintf(g_reply, sizeof(g_reply), "ERR stopping\n");
        g_cmd_completed_id = g_pending_id;
        g_pending_action = 0;
        g_pending_id = 0;
    }
    StateUnlock();
    if (g_cmd_done)
        SetEvent(g_cmd_done);
    RestoreDefaults();
}

static SERVICE_STATUS_HANDLE g_ssh;
static SERVICE_STATUS g_ss;
static SRWLOCK g_status_lock = SRWLOCK_INIT;

static void ReportStatus(DWORD state, DWORD accepted, DWORD checkpoint, DWORD wait_hint)
{
    AcquireSRWLockExclusive(&g_status_lock);
    g_ss.dwCurrentState = state;
    g_ss.dwControlsAccepted = accepted;
    g_ss.dwCheckPoint = checkpoint;
    g_ss.dwWaitHint = wait_hint;
    if (g_ssh)
        SetServiceStatus(g_ssh, &g_ss);
    ReleaseSRWLockExclusive(&g_status_lock);
}

static void ReportInterrogate(void)
{
    AcquireSRWLockExclusive(&g_status_lock);
    if (g_ssh)
        SetServiceStatus(g_ssh, &g_ss);
    ReleaseSRWLockExclusive(&g_status_lock);
}

static void ReportStoppedWithError(DWORD err)
{
    AcquireSRWLockExclusive(&g_status_lock);
    g_ss.dwWin32ExitCode = err;
    g_ss.dwCurrentState = SERVICE_STOPPED;
    g_ss.dwControlsAccepted = 0;
    g_ss.dwCheckPoint = 0;
    g_ss.dwWaitHint = 0;
    if (g_ssh)
        SetServiceStatus(g_ssh, &g_ss);
    ReleaseSRWLockExclusive(&g_status_lock);
}

static DWORD WINAPI ServiceCtrlHandler(DWORD ctrl, DWORD evtype, LPVOID data, LPVOID ctx)
{
    (void)data;
    (void)ctx;
    switch (ctrl) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        ReportStatus(SERVICE_STOP_PENDING, 0, 1, STOP_WAIT_HINT_MS);
        if (g_stop_event)
            SetEvent(g_stop_event);
        break;
    case SERVICE_CONTROL_POWEREVENT:
        if (evtype == PBT_APMRESUMEAUTOMATIC || evtype == PBT_APMRESUMESUSPEND ||
            evtype == PBT_APMRESUMECRITICAL || evtype == PBT_APMPOWERSTATUSCHANGE) {
            if (g_resume_event)
                SetEvent(g_resume_event);
        }
        break;
    case SERVICE_CONTROL_INTERROGATE:
        ReportInterrogate();
        break;
    default:
        break;
    }
    return NO_ERROR;
}

static void WINAPI ServiceMain(DWORD argc, LPSTR *argv)
{
    (void)argc;
    (void)argv;
    g_ss.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ss.dwServiceSpecificExitCode = 0;
    g_ss.dwWin32ExitCode = 0;
    g_ss.dwCurrentState = SERVICE_START_PENDING;
    g_ss.dwControlsAccepted = 0;
    g_ss.dwCheckPoint = 0;
    g_ss.dwWaitHint = 10000;
    g_ssh = RegisterServiceCtrlHandlerExA(SERVICE_NAME, ServiceCtrlHandler, NULL);
    if (!g_ssh)
        return;
    ReportStatus(SERVICE_START_PENDING, 0, 1, 10000);
    LogOpen();
    Logf("service: starting");
    if (CreateRuntimeEvents() != 0 || StartPipeServer() != 0) {
        DWORD err = GetLastError();

        Logf("service: FAILED create runtime (error %lu)", err);
        ReportStoppedWithError(err);
        LogClose();
        return;
    }
    ReportStatus(SERVICE_RUNNING,
                 SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_POWEREVENT,
                 0, 0);
    GuardLoop();
    ReportStatus(SERVICE_STOP_PENDING, 0, 1, 10000);
    {
        int workers_stopped = StopPipeServer();

        Logf("service: stopped");
        LogClose();
        if (workers_stopped)
            CloseRuntimeEvents();
    }
    ReportStatus(SERVICE_STOPPED, 0, 0, 0);
}

static BOOL WINAPI ConsoleCtrlHandler(DWORD type)
{
    (void)type;
    if (g_stop_event)
        SetEvent(g_stop_event);
    return TRUE;
}

static void Usage(FILE *out)
{
    fputs("Usage: NQGuard.exe [--once | --console | --restore]\n"
          "  --once      Apply clocks and PPT once, print status, then exit\n"
          "  --console   Run the guard loop in the foreground\n"
          "  --restore   Restore GFXCLK soft limits to auto and PPT to 80 W\n"
          "  no option   Run as Windows service NQGuard\n"
          "Hotkey and OSD are provided by NQGuardAgent.exe.\n", out);
}

int main(int argc, char **argv)
{
    InitializeCriticalSection(&g_state_lock);
    ConfigDefaults(&g_cfg);
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    if (argc > 1 && !strcmp(argv[1], "--once")) {
        int did_power = 0;
        int ok;

        LogSetConsole(1);
        LogOpen();
        ok = ApplyFull(1, 1, 0, &did_power);
        BuildReply();
        {
            char reply[512];
            ReadReply(reply, sizeof(reply));
            printf("%s", reply);
        }
        Logf("once: %s", ok ? "OK" : "FAILED");
        LogClose();
        DeleteCriticalSection(&g_state_lock);
        return ok && g_cfg_last_error[0] == '\0' ? 0 : 1;
    }
    if (argc > 1 && !strcmp(argv[1], "--restore")) {
        int ok;

        LogSetConsole(1);
        LogOpen();
        ok = RestoreDefaults();
        LogClose();
        DeleteCriticalSection(&g_state_lock);
        return ok ? 0 : 1;
    }
    if (argc > 1 && !strcmp(argv[1], "--console")) {
        LogSetConsole(1);
        LogOpen();
        if (CreateRuntimeEvents() != 0 || StartPipeServer() != 0) {
            Logf("console: FAILED create runtime (error %lu)", GetLastError());
            LogClose();
            return 1;
        }
        SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
        Logf("console: starting");
        GuardLoop();
        if (StopPipeServer()) {
            CloseRuntimeEvents();
            Logf("console: stopped");
            LogClose();
            DeleteCriticalSection(&g_state_lock);
        }
        return 0;
    }
    if (argc > 1) {
        Usage(stderr);
        return 2;
    }
    {
        SERVICE_TABLE_ENTRYA table[] = {
            { (LPSTR)SERVICE_NAME, ServiceMain },
            { NULL, NULL }
        };
        if (!StartServiceCtrlDispatcherA(table)) {
            LogSetConsole(1);
            LogOpen();
            Logf("service dispatcher failed: %lu", GetLastError());
            LogClose();
            return 1;
        }
    }
    DeleteCriticalSection(&g_state_lock);
    return 0;
}
