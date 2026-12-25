// SPDX-License-Identifier: LGPL-3.0-or-later
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sddl.h>
#include <stdarg.h>
#include <stdio.h>

#include "gpu.h"
#include "smu.h"

#define OFF_MSG     0xA08u
#define OFF_PARAM   0xA48u
#define OFF_RESP    0xA68u

#define MSG_GET_VERSION 0x02u
#define MSG_GET_DRIVER_IF_VERSION 0x03u
#define MSG_GET_RUNNING_FEATURES_LOW 0x0Cu
#define MSG_GET_RUNNING_FEATURES_HIGH 0x0Du
#define MSG_SET_SOFT_MIN 0x19u
#define MSG_SET_SOFT_MAX 0x1Au
#define MSG_GET_MIN_DPM 0x1Du
#define MSG_GET_MAX_DPM 0x1Eu
#define MSG_GET_DPM_BY_INDEX 0x1Fu
#define MSG_GET_DC_MAX_DPM 0x27u
#define MSG_SET_PPT     0x32u
#define MSG_GET_PPT     0x33u

#define RESP_OK         0x01u
#define RESP_FAILED     0xFFu
#define RESP_UNKNOWN    0xFEu
#define RESP_PREREQ     0xFDu
#define RESP_BUSY       0xFCu

static void set_err(char *err, size_t errlen, const char *fmt, ...);

static INIT_ONCE g_mutex_once = INIT_ONCE_STATIC_INIT;
static HANDLE g_mailbox_mutex;

static BOOL CALLBACK InitMailboxMutex(PINIT_ONCE once, PVOID param, PVOID *context)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    SECURITY_ATTRIBUTES sa;

    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &sd, NULL)) {
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        g_mailbox_mutex = CreateMutexW(&sa, FALSE, L"Global\\NQGuard.SmuMailbox");
        LocalFree(sd);
    } else {
        g_mailbox_mutex = CreateMutexW(NULL, FALSE, L"Global\\NQGuard.SmuMailbox");
    }
    if (!g_mailbox_mutex && GetLastError() == ERROR_ACCESS_DENIED)
        g_mailbox_mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE,
                                     L"Global\\NQGuard.SmuMailbox");
    return TRUE;
}

static int AcquireMailbox(char *err, size_t errlen)
{
    InitOnceExecuteOnce(&g_mutex_once, InitMailboxMutex, NULL, NULL);
    if (!g_mailbox_mutex) {
        set_err(err, errlen, "cannot create SMU mailbox mutex (error %lu)", GetLastError());
        return -1;
    }
    {
        DWORD wait = WaitForSingleObject(g_mailbox_mutex, 1000);

        if (wait == WAIT_ABANDONED)
            return 0;
        if (wait != WAIT_OBJECT_0) {
            set_err(err, errlen, "timed out waiting for SMU mailbox mutex");
            return -1;
        }
    }
    return 0;
}



static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static const char *response_name(uint32_t r)
{
    switch (r) {
    case RESP_OK: return "OK";
    case RESP_FAILED: return "command failed";
    case RESP_UNKNOWN: return "unknown command";
    case RESP_PREREQ: return "prerequisite failed";
    case RESP_BUSY: return "busy";
    default: return "unexpected response";
    }
}

int smu_mailbox_ready(struct gpu *gpu)
{
    uint32_t value = 0;

    return gpu_mmio_read(gpu, OFF_RESP, &value) == 0 && value != 0xffffffffu;
}

static int WaitResponse(struct gpu *gpu, uint32_t timeout_ms, uint32_t *resp,
                        uint16_t msg, char *err, size_t errlen)
{
    uint64_t deadline = GetTickCount64() + timeout_ms;

    for (;;) {
        if (gpu_mmio_read(gpu, OFF_RESP, resp) != 0) {
            set_err(err, errlen, "SMU mailbox read failed (message 0x%02x)", msg);
            return -1;
        }
        if (*resp == 0xffffffffu) {
            set_err(err, errlen, "SMU mailbox read failed (message 0x%02x)", msg);
            return -1;
        }
        if (*resp != 0)
            return 0;
        if (GetTickCount64() >= deadline) {
            set_err(err, errlen, "SMU message 0x%02x timeout or GPU asleep", msg);
            return -1;
        }
        Sleep(1);
    }
}

static int smu_command(struct gpu *gpu, uint16_t msg, uint32_t param,
                       uint32_t *out, uint32_t timeout_ms,
                       char *err, size_t errlen)
{
    uint32_t resp = 0;
    char pending_err[128] = "";
    int rc = -1;

    if (AcquireMailbox(err, errlen) != 0)
        return -1;
    if (WaitResponse(gpu, 250, &resp, msg, pending_err, sizeof(pending_err)) != 0) {
        if (WaitResponse(gpu, 5000, &resp, msg, pending_err, sizeof(pending_err)) != 0) {
            set_err(err, errlen, "SMU mailbox unresponsive; resetting (message 0x%02x)", msg);
            if (gpu_mmio_write(gpu, OFF_RESP, RESP_FAILED) != 0) {
                set_err(err, errlen, "SMU mailbox recovery failed (message 0x%02x)", msg);
                goto done;
            }
        }
    }
    if (gpu_mmio_write(gpu, OFF_RESP, 0) != 0) {
        set_err(err, errlen, "SMU mailbox clear failed (message 0x%02x)", msg);
        goto done;
    }
    if (gpu_mmio_write(gpu, OFF_PARAM, param) != 0 ||
        gpu_mmio_write(gpu, OFF_MSG, msg) != 0) {
        (void)gpu_mmio_write(gpu, OFF_RESP, RESP_FAILED);
        set_err(err, errlen, "SMU mailbox write failed (message 0x%02x)", msg);
        goto done;
    }
    if (WaitResponse(gpu, timeout_ms, &resp, msg, err, errlen) != 0)
        goto done;
    if (out) {
        if (gpu_mmio_read(gpu, OFF_PARAM, out) != 0) {
            set_err(err, errlen, "SMU mailbox parameter read failed (message 0x%02x)", msg);
            goto done;
        }
    }
    if (resp != RESP_OK) {
        set_err(err, errlen, "SMU message 0x%02x failed: response 0x%02x (%s)",
                msg, resp, response_name(resp));
        goto done;
    }
    rc = 0;
done:
    ReleaseMutex(g_mailbox_mutex);
    return rc;
}

int smu_get_version(struct gpu *gpu, uint32_t *version, char *err, size_t errlen)
{
    return smu_command(gpu, MSG_GET_VERSION, 0, version, 1000, err, errlen);
}

int smu_get_driver_if_version(struct gpu *gpu, uint32_t *version, char *err, size_t errlen)
{
    return smu_command(gpu, MSG_GET_DRIVER_IF_VERSION, 0, version, 1000, err, errlen);
}

int smu_get_running_features(struct gpu *gpu, uint32_t *low, uint32_t *high,
                             char *err, size_t errlen)
{
    int rc = smu_command(gpu, MSG_GET_RUNNING_FEATURES_LOW, 0, low, 1000, err, errlen);
    if (rc != 0)
        return rc;
    return smu_command(gpu, MSG_GET_RUNNING_FEATURES_HIGH, 0, high, 1000, err, errlen);
}

int smu_get_ppt_watts(struct gpu *gpu, uint32_t *watts, char *err, size_t errlen)
{
    uint32_t value = 0;
    int rc = smu_command(gpu, MSG_GET_PPT, 0, &value, 1000, err, errlen);
    if (rc != 0)
        return rc;
    if (value == 0 || value > 2000) {
        set_err(err, errlen, "SMU returned implausible PPT limit %u W", value);
        return -1;
    }
    *watts = value;
    return 0;
}

int smu_set_ppt_watts(struct gpu *gpu, uint32_t watts, char *err, size_t errlen)
{
    return smu_command(gpu, MSG_SET_PPT, watts, NULL, 1500, err, errlen);
}

int smu_get_dpm_limit(struct gpu *gpu, enum smu_dpm_limit which, uint32_t clk_id,
                      uint32_t *mhz, char *err, size_t errlen)
{
    uint16_t msg;
    uint32_t value = 0;
    int rc;

    switch (which) {
    case SMU_DPM_LIMIT_MIN: msg = MSG_GET_MIN_DPM; break;
    case SMU_DPM_LIMIT_MAX: msg = MSG_GET_MAX_DPM; break;
    case SMU_DPM_LIMIT_DC_MAX: msg = MSG_GET_DC_MAX_DPM; break;
    default:
        set_err(err, errlen, "unsupported DPM limit query");
        return -1;
    }
    rc = smu_command(gpu, msg, clk_id << 16, &value, 1000, err, errlen);
    if (rc != 0)
        return rc;
    *mhz = value;
    return 0;
}

int smu_get_dpm_level(struct gpu *gpu, uint32_t clk_id, uint32_t index,
                      uint32_t *mhz, char *err, size_t errlen)
{
    uint32_t value = 0;
    int rc = smu_command(gpu, MSG_GET_DPM_BY_INDEX, (clk_id << 16) | (index & 0xffu),
                         &value, 1000, err, errlen);
    if (rc != 0)
        return rc;
    *mhz = value & 0x7fffffffu;
    return 0;
}

int smu_set_soft_min(struct gpu *gpu, uint32_t clk_id, uint32_t mhz_or_auto,
                     char *err, size_t errlen)
{
    uint32_t param = (clk_id << 16) | (mhz_or_auto & 0xffffu);
    return smu_command(gpu, MSG_SET_SOFT_MIN, param, NULL, 1500, err, errlen);
}

int smu_set_soft_max(struct gpu *gpu, uint32_t clk_id, uint32_t mhz_or_auto,
                     char *err, size_t errlen)
{
    uint32_t param = (clk_id << 16) | (mhz_or_auto & 0xffffu);
    return smu_command(gpu, MSG_SET_SOFT_MAX, param, NULL, 1500, err, errlen);
}
