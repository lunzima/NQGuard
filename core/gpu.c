// SPDX-License-Identifier: LGPL-3.0-or-later
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu.h"

typedef BOOL (WINAPI *fn_IsInpOutDriverOpen)(void);
typedef PBYTE (WINAPI *fn_MapPhysToLin)(uintptr_t, size_t, HANDLE *);
typedef ULONG (WINAPI *fn_UnmapPhysicalMemory)(HANDLE, uintptr_t);

#define MP1_MMIO_PAGE_OFFSET 0x58000u
#define MP1_MMIO_PAGE_SIZE   0x1000u
#define NAVI33_DEVICE_MIN    0x7480u
#define NAVI33_DEVICE_MAX    0x7499u
#define INPOUT_SERVICE       "inpoutx64"
#define INPOUT_IMAGE_PATH    "System32\\Drivers\\inpoutx64.sys"
#define INPOUT_MARKER_DIR    "C:\\ProgramData\\NQGuard"
#define INPOUT_MARKER_PATH   INPOUT_MARKER_DIR "\\inpout-owned"

#define WINRING0_SERVICE "NQGuardWinRing0"
#define WINRING0_DEVICE "\\\\.\\WinRing0_1_2_0"
#define WINRING0_SYS_PATH "C:\\ProgramData\\NQGuard\\WinRing0x64.sys"
#define OLS_TYPE 40000u
#define IOCTL_OLS_READ_PCI_CONFIG CTL_CODE(OLS_TYPE, 0x851, METHOD_BUFFERED, FILE_READ_ACCESS)

typedef struct {
    ULONG pci_address;
    ULONG pci_offset;
} OLS_READ_PCI_CONFIG_INPUT;

struct gpu {
    HMODULE inpout;
    fn_UnmapPhysicalMemory unmap_phys;
    uint32_t pci_address;
    uint16_t device_id;
    uint8_t revision;
    uint64_t bar5;
    HANDLE section;
    HANDLE winring0;
    struct gpu_wake *wake;
    volatile uint32_t *mmio;
};

int gpu_wake_start(struct gpu_wake **out, uint16_t device_id);
void gpu_wake_stop(struct gpu_wake *wake);

static void set_err(char *err, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (!err || !errlen)
        return;
    va_start(ap, fmt);
    vsnprintf(err, errlen, fmt, ap);
    va_end(ap);
}

static int module_file(const char *name, char *out, size_t outlen)
{
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)outlen);
    char *slash;
    if (!n || n >= outlen)
        return -1;
    slash = strrchr(out, '\\');
    if (!slash)
        return -1;
    if ((size_t)(slash - out) + 1 + strlen(name) + 1 > outlen)
        return -1;
    memcpy(slash + 1, name, strlen(name) + 1);
    return 0;
}

static int service_state(void)
{
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc;
    SERVICE_STATUS status;
    int rc;

    if (!scm)
        return -1;
    svc = OpenServiceA(scm, INPOUT_SERVICE, SERVICE_QUERY_STATUS);
    if (!svc) {
        rc = GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST ? 0 : -1;
        CloseServiceHandle(scm);
        return rc;
    }
    rc = QueryServiceStatus(svc, &status) ?
          (status.dwCurrentState == SERVICE_RUNNING ? 1 : 2) : -1;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return rc;
}

static int wait_service_state(SC_HANDLE svc, DWORD wanted, int attempts)
{
    SERVICE_STATUS status;
    int i;

    for (i = 0; i < attempts; i++) {
        if (QueryServiceStatus(svc, &status) && status.dwCurrentState == wanted)
            return 0;
        Sleep(25);
    }
    return -1;
}

static int ensure_service_running(char *err, size_t errlen)
{
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc;
    SERVICE_STATUS status;
    DWORD e;
    int rc = 0;

    if (!scm) {
        set_err(err, errlen, "cannot open service manager (error %lu)", GetLastError());
        return -1;
    }
    svc = OpenServiceA(scm, INPOUT_SERVICE, SERVICE_QUERY_STATUS);
    if (!svc) {
        set_err(err, errlen, "cannot query %s service (error %lu)", INPOUT_SERVICE, GetLastError());
        CloseServiceHandle(scm);
        return -1;
    }
    if (!QueryServiceStatus(svc, &status)) {
        set_err(err, errlen, "cannot query %s service (error %lu)", INPOUT_SERVICE, GetLastError());
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return -1;
    }
    CloseServiceHandle(svc);
    if (status.dwCurrentState == SERVICE_RUNNING) {
        CloseServiceHandle(scm);
        return 0;
    }
    svc = OpenServiceA(scm, INPOUT_SERVICE, SERVICE_START | SERVICE_QUERY_STATUS);
    if (!svc) {
        e = GetLastError();
        if (e == ERROR_ACCESS_DENIED)
            set_err(err, errlen, "%s is stopped and needs administrator rights to start", INPOUT_SERVICE);
        else
            set_err(err, errlen, "cannot open %s service for start (error %lu)", INPOUT_SERVICE, e);
        CloseServiceHandle(scm);
        return -1;
    }
    if (!StartServiceA(svc, 0, NULL)) {
        e = GetLastError();
        if (e != ERROR_SERVICE_ALREADY_RUNNING) {
            set_err(err, errlen, "cannot start %s service (error %lu)", INPOUT_SERVICE, e);
            rc = -1;
        }
    }
    if (rc == 0 && wait_service_state(svc, SERVICE_RUNNING, 100) != 0) {
        set_err(err, errlen, "%s service did not reach running state", INPOUT_SERVICE);
        rc = -1;
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return rc;
}

int gpu_driver_install(char *err, size_t errlen)
{
    int present = service_state();
    char path[1024];
    HMODULE dll;
    fn_IsInpOutDriverOpen open_driver;

    if (present < 0) {
        set_err(err, errlen, "cannot query %s service", INPOUT_SERVICE);
        return -1;
    }
    if (present > 0)
        return ensure_service_running(err, errlen);

    if (module_file("inpoutx64.dll", path, sizeof(path)) != 0 ||
        !(dll = LoadLibraryA(path))) {
        set_err(err, errlen, "cannot load inpoutx64.dll next to the executable");
        return -1;
    }
    open_driver = (fn_IsInpOutDriverOpen)(void *)GetProcAddress(dll, "IsInpOutDriverOpen");
    if (!open_driver || !open_driver()) {
        set_err(err, errlen, "InpOut failed to install/start its driver (run elevated)");
        FreeLibrary(dll);
        return -1;
    }
    FreeLibrary(dll);
    if (service_state() <= 0) {
        set_err(err, errlen, "InpOut reported success but %s service is unavailable", INPOUT_SERVICE);
        return -1;
    }
    if (ensure_service_running(err, errlen) != 0)
        return -1;
    {
        HANDLE h;
        DWORD written = 0;
        const char marker[] = INPOUT_IMAGE_PATH;

        CreateDirectoryA(INPOUT_MARKER_DIR, NULL);
        h = CreateFileA(INPOUT_MARKER_PATH, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE ||
            !WriteFile(h, marker, (DWORD)strlen(marker), &written, NULL) ||
            written != (DWORD)strlen(marker)) {
            DWORD e = GetLastError();
            if (h != INVALID_HANDLE_VALUE)
                CloseHandle(h);
            DeleteFileA(INPOUT_MARKER_PATH);
            set_err(err, errlen, "cannot record InpOut ownership (error %lu); driver was installed but will not be removed automatically", e);
            return -1;
        }
        CloseHandle(h);
    }
    return 0;
}

static int remove_driver_file(char *err, size_t errlen)
{
    char path[MAX_PATH];
    DWORD len;
    int i;

    len = GetSystemDirectoryA(path, (DWORD)sizeof(path));
    if (!len || len + strlen("\\drivers\\inpoutx64.sys") + 1 > sizeof(path)) {
        set_err(err, errlen, "cannot resolve system driver directory");
        return -1;
    }
    strcat(path, "\\drivers\\inpoutx64.sys");
    for (i = 0; i < 100; i++) {
        if (DeleteFileA(path) || GetLastError() == ERROR_FILE_NOT_FOUND)
            return 0;
        Sleep(25);
    }
    set_err(err, errlen, "cannot remove driver file %s (error %lu)", path, GetLastError());
    return -1;
}

static int owned_driver_matches(char *err, size_t errlen)
{
    DWORD attrs = GetFileAttributesA(INPOUT_MARKER_PATH);
    SC_HANDLE scm, svc;
    DWORD needed = 0;
    QUERY_SERVICE_CONFIGA *cfg;
    int matched;

    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY))
        return 0;
    scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    svc = scm ? OpenServiceA(scm, INPOUT_SERVICE, SERVICE_QUERY_CONFIG) : NULL;
    if (!svc) {
        DWORD e = GetLastError();
        if (scm)
            CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_DOES_NOT_EXIST)
            return 1;
        set_err(err, errlen, "cannot inspect %s ownership (error %lu)", INPOUT_SERVICE, e);
        return -1;
    }
    QueryServiceConfigA(svc, NULL, 0, &needed);
    cfg = needed ? malloc(needed) : NULL;
    if (!cfg || !QueryServiceConfigA(svc, cfg, needed, &needed)) {
        DWORD e = GetLastError();
        free(cfg);
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        set_err(err, errlen, "cannot query %s image path (error %lu)", INPOUT_SERVICE, e);
        return -1;
    }
    matched = _stricmp(cfg->lpBinaryPathName, INPOUT_IMAGE_PATH) == 0;
    free(cfg);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (!matched) {
        DeleteFileA(INPOUT_MARKER_PATH);
        set_err(err, errlen, "%s is no longer the NQGuard-created driver; shared driver preserved", INPOUT_SERVICE);
        return 0;
    }
    return 1;
}

int gpu_driver_uninstall(char *err, size_t errlen)
{
    int present = service_state();
    int owned;
    SC_HANDLE scm, svc;
    SERVICE_STATUS status;
    DWORD e;

    if (present < 0) {
        set_err(err, errlen, "cannot query %s service", INPOUT_SERVICE);
        return -1;
    }
    owned = owned_driver_matches(err, errlen);
    if (owned < 0)
        return -1;
    if (!owned) {
        if (!err || !err[0])
            set_err(err, errlen, "%s was not installed by NQGuard; shared driver preserved", INPOUT_SERVICE);
        return 0;
    }
    if (present == 0) {
        if (remove_driver_file(err, errlen) != 0)
            return -1;
        DeleteFileA(INPOUT_MARKER_PATH);
        return 0;
    }

    scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    svc = scm ? OpenServiceA(scm, INPOUT_SERVICE, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE) : NULL;
    if (!svc) {
        e = GetLastError();
        if (scm)
            CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_DOES_NOT_EXIST) {
            if (remove_driver_file(err, errlen) != 0)
                return -1;
            DeleteFileA(INPOUT_MARKER_PATH);
            return 0;
        }
        set_err(err, errlen, "cannot open %s for removal (error %lu)", INPOUT_SERVICE, e);
        return -1;
    }
    if (!QueryServiceStatus(svc, &status)) {
        set_err(err, errlen, "cannot query %s state (error %lu)", INPOUT_SERVICE, GetLastError());
        goto fail;
    }
    if (status.dwCurrentState != SERVICE_STOPPED) {
        if (!ControlService(svc, SERVICE_CONTROL_STOP, &status)) {
            e = GetLastError();
            if (e != ERROR_SERVICE_NOT_ACTIVE && e != ERROR_SERVICE_CANNOT_ACCEPT_CTRL) {
                set_err(err, errlen, "cannot stop %s (error %lu); is another client using it?",
                        INPOUT_SERVICE, e);
                goto fail;
            }
        }
    }
    if (wait_service_state(svc, SERVICE_STOPPED, 200) != 0) {
        set_err(err, errlen, "%s did not stop (busy)", INPOUT_SERVICE);
        goto fail;
    }
    if (!DeleteService(svc)) {
        e = GetLastError();
        if (e != ERROR_SERVICE_MARKED_FOR_DELETE) {
            set_err(err, errlen, "cannot delete %s service (error %lu)", INPOUT_SERVICE, e);
            goto fail;
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (remove_driver_file(err, errlen) != 0)
        return -1;
    DeleteFileA(INPOUT_MARKER_PATH);
    return 0;

fail:
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return -1;
}

static int read_pci_dword(struct gpu *g, uint32_t address, DWORD reg, DWORD *value)
{
    OLS_READ_PCI_CONFIG_INPUT in;
    DWORD returned = 0;

    if (!g || !g->winring0 || !value)
        return 0;
    in.pci_address = address;
    in.pci_offset = reg;
    if (!DeviceIoControl(g->winring0, IOCTL_OLS_READ_PCI_CONFIG,
                         &in, sizeof(in), value, sizeof(*value), &returned, NULL))
        return 0;
    return returned == sizeof(*value);
}

static int service_image_matches(SC_HANDLE svc, const char *expected, int *matches,
                                 char *err, size_t errlen)
{
    DWORD needed = 0;
    DWORD e;
    QUERY_SERVICE_CONFIGA *cfg = NULL;
    char *image;
    char *quote;
    int rc = -1;

    *matches = 0;
    if (!QueryServiceConfigA(svc, NULL, 0, &needed)) {
        e = GetLastError();
        if (e != ERROR_INSUFFICIENT_BUFFER) {
            set_err(err, errlen, "cannot read WinRing0 driver service configuration (error %lu)", e);
            return -1;
        }
    }
    if (needed == 0) {
        set_err(err, errlen, "WinRing0 driver service has an empty configuration");
        return -1;
    }
    cfg = malloc(needed);
    if (!cfg) {
        set_err(err, errlen, "out of memory reading WinRing0 driver service configuration");
        return -1;
    }
    if (!QueryServiceConfigA(svc, cfg, needed, &needed)) {
        set_err(err, errlen, "cannot read WinRing0 driver service configuration (error %lu)", GetLastError());
        goto out;
    }
    image = cfg->lpBinaryPathName;
    if (image[0] == '"') {
        image++;
        quote = strchr(image, '"');
        if (quote)
            *quote = '\0';
        else
            image = NULL;
    }
    if (image && strncmp(image, "\\??\\", 4) == 0)
        image += 4;
    if (image)
        *matches = _stricmp(image, expected) == 0;
    rc = 0;
out:
    free(cfg);
    return rc;
}

static int winring0_open(struct gpu *g, char *err, size_t errlen)
{
    SC_HANDLE scm = NULL;
    SC_HANDLE svc = NULL;
    SERVICE_STATUS status;
    DWORD e;
    int matches = 0;
    int rc = -1;

    if (g->winring0)
        return 0;
    scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        set_err(err, errlen, "cannot open service manager (error %lu)", GetLastError());
        return -1;
    }
    svc = OpenServiceA(scm, WINRING0_SERVICE, SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS);
    if (!svc) {
        e = GetLastError();
        if (e == ERROR_SERVICE_DOES_NOT_EXIST)
            set_err(err, errlen, "WinRing0 driver service is missing; reinstall NQGuard");
        else
            set_err(err, errlen, "cannot open WinRing0 driver service (error %lu)", e);
        goto out;
    }
    if (!QueryServiceStatus(svc, &status)) {
        set_err(err, errlen, "cannot query WinRing0 driver service (error %lu)", GetLastError());
        goto out;
    }
    if (status.dwCurrentState != SERVICE_RUNNING) {
        CloseServiceHandle(svc);
        svc = OpenServiceA(scm, WINRING0_SERVICE,
                           SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | SERVICE_START);
        if (!svc) {
            e = GetLastError();
            if (e == ERROR_ACCESS_DENIED)
                set_err(err, errlen, "WinRing0 driver service is stopped and needs administrator rights to start");
            else
                set_err(err, errlen, "cannot open WinRing0 driver service for start (error %lu)", e);
            goto out;
        }
        if (service_image_matches(svc, WINRING0_SYS_PATH, &matches, err, errlen) != 0)
            goto out;
        if (!matches) {
            set_err(err, errlen, "WinRing0 driver service points to a different image");
            goto out;
        }
        if (!StartServiceA(svc, 0, NULL)) {
            e = GetLastError();
            if (e != ERROR_SERVICE_ALREADY_RUNNING) {
                set_err(err, errlen, "cannot start WinRing0 driver service (error %lu)", e);
                goto out;
            }
        }
        if (wait_service_state(svc, SERVICE_RUNNING, 100) != 0) {
            set_err(err, errlen, "WinRing0 driver service did not reach running state");
            goto out;
        }
    } else {
        if (service_image_matches(svc, WINRING0_SYS_PATH, &matches, err, errlen) != 0)
            goto out;
        if (!matches) {
            set_err(err, errlen, "WinRing0 driver service points to a different image");
            goto out;
        }
    }
    CloseServiceHandle(svc);
    svc = NULL;
    CloseServiceHandle(scm);
    scm = NULL;

    g->winring0 = CreateFileA(WINRING0_DEVICE, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (g->winring0 == INVALID_HANDLE_VALUE) {
        e = GetLastError();
        g->winring0 = NULL;
        set_err(err, errlen, "cannot open WinRing0 device (error %lu)", e);
        goto out;
    }
    rc = 0;
out:
    if (svc)
        CloseServiceHandle(svc);
    if (scm)
        CloseServiceHandle(scm);
    return rc;
}

static int scan_navi33(struct gpu *g)
{
    DWORD bus, dev, fn, id;
    uint16_t fallback_id = 0;
    uint32_t fallback_addr = 0;

    for (bus = 0; bus < 256; bus++) {
        for (dev = 0; dev < 32; dev++) {
            uint32_t addr = (bus << 8) | (dev << 3);
            if (!read_pci_dword(g, addr, 0, &id) || (id & 0xffffu) != 0x1002u)
                continue;
            for (fn = 0; fn < 8; fn++) {
                addr = (bus << 8) | (dev << 3) | fn;
                if (fn && !read_pci_dword(g, addr, 0, &id))
                    continue;
                if ((id & 0xffffu) != 0x1002u)
                    continue;
                if ((id >> 16) < NAVI33_DEVICE_MIN || (id >> 16) > NAVI33_DEVICE_MAX)
                    continue;
                if ((id >> 16) == 0x7480u) {
                    g->device_id = 0x7480u;
                    g->pci_address = addr;
                    return 0;
                }
                if (!fallback_id) {
                    fallback_id = (uint16_t)(id >> 16);
                    fallback_addr = addr;
                }
            }
        }
    }
    if (!fallback_id)
        return -1;
    g->device_id = fallback_id;
    g->pci_address = fallback_addr;
    return 0;
}

struct gpu *gpu_open(char *err, size_t errlen)
{
    struct gpu *g = calloc(1, sizeof(*g));
    char path[1024];
    fn_IsInpOutDriverOpen inpout_open;
    fn_MapPhysToLin map_phys;
    DWORD cfg, lo, hi;
    int present;

    if (!g) {
        set_err(err, errlen, "out of memory");
        return NULL;
    }
    present = service_state();
    if (present == 0) {
        if (gpu_driver_install(err, errlen) != 0)
            goto fail;
        present = service_state();
    }
    if (present < 0) {
        set_err(err, errlen, "cannot query inpoutx64 service state");
        goto fail;
    }
    if (ensure_service_running(err, errlen) != 0)
        goto fail;

    if (module_file("inpoutx64.dll", path, sizeof(path)) != 0 ||
        !(g->inpout = LoadLibraryA(path))) {
        set_err(err, errlen, "cannot load inpoutx64.dll next to the executable");
        goto fail;
    }
    inpout_open = (fn_IsInpOutDriverOpen)(void *)GetProcAddress(g->inpout, "IsInpOutDriverOpen");
    map_phys = (fn_MapPhysToLin)(void *)GetProcAddress(g->inpout, "MapPhysToLin");
    g->unmap_phys = (fn_UnmapPhysicalMemory)(void *)GetProcAddress(g->inpout, "UnmapPhysicalMemory");
    if (!inpout_open || !map_phys || !g->unmap_phys || !inpout_open()) {
        set_err(err, errlen, "inpoutx64 runtime is unavailable");
        goto fail;
    }
    if (winring0_open(g, err, errlen) != 0)
        goto fail;
    if (scan_navi33(g) != 0) {
        set_err(err, errlen, "no Navi 33 PCI device (1002:7480..7499) found");
        goto fail;
    }
    /* Runtime D3 clears PCI memory decoding; wake before validating it. */
    {
        ULONGLONG deadline = GetTickCount64() + 2000;

        for (;;) {
            if (!g->wake && gpu_wake_start(&g->wake, g->device_id) != 0)
                g->wake = NULL;
            if (g->wake)
                gpu_wake_touch(g->wake);
            if (!read_pci_dword(g, g->pci_address, 0x04, &cfg))
                goto pci_fail;
            if ((cfg & 2u) || GetTickCount64() >= deadline)
                break;
            Sleep(25);
        }
    }
    if (!(cfg & 2u)) {
        set_err(err, errlen,
                "GPU memory space decoding is disabled in PCI command register (0x%08lx, D3D11 wake %s)",
                (unsigned long)cfg, g->wake ? "active" : "unavailable");
        goto fail;
    }
    if (!read_pci_dword(g, g->pci_address, 0x08, &cfg))
        goto pci_fail;
    g->revision = (uint8_t)(cfg & 0xffu);
    if (!read_pci_dword(g, g->pci_address, 0x24, &lo) ||
        !read_pci_dword(g, g->pci_address, 0x28, &hi))
        goto pci_fail;
    g->bar5 = (uint64_t)(lo & 0xfffffff0u);
    if (lo & 4u)
        g->bar5 |= (uint64_t)hi << 32;
    if (g->bar5 < 0x100000u || g->bar5 == 0xfffffffffffffff0ULL) {
        set_err(err, errlen, "invalid BAR5 base 0x%llx", (unsigned long long)g->bar5);
        goto fail;
    }
    g->mmio = (volatile uint32_t *)map_phys((uintptr_t)(g->bar5 + MP1_MMIO_PAGE_OFFSET),
                                            MP1_MMIO_PAGE_SIZE, &g->section);
    if (!g->mmio) {
        set_err(err, errlen, "cannot map GPU BAR5 page 0x%llx",
                (unsigned long long)(g->bar5 + MP1_MMIO_PAGE_OFFSET));
        goto fail;
    }
    return g;

pci_fail:
    set_err(err, errlen, "cannot read PCI configuration");
fail:
    gpu_close(g);
    return NULL;
}

void gpu_close(struct gpu *g)
{
    if (!g)
        return;
    if (g->mmio && g->unmap_phys)
        g->unmap_phys(g->section, (uintptr_t)g->mmio);
    if (g->wake)
        gpu_wake_stop(g->wake);
    if (g->winring0)
        CloseHandle(g->winring0);
    if (g->inpout)
        FreeLibrary(g->inpout);
    free(g);
}

struct gpu_wake *gpu_wake_get(struct gpu *g) { return g->wake; }
uint16_t gpu_device_id(const struct gpu *g) { return g->device_id; }
uint8_t gpu_revision(const struct gpu *g) { return g->revision; }
uint32_t gpu_pci_address(const struct gpu *g) { return g->pci_address; }
uint64_t gpu_bar5(const struct gpu *g) { return g->bar5; }
const char *gpu_backend_name(const struct gpu *g)
{
    (void)g;
    return "inpoutx64/WinRing0";
}

int gpu_mmio_read(struct gpu *g, uint32_t offset, uint32_t *value)
{
    if (!value)
        return -1;
    *value = g->mmio[offset / 4];
    return 0;
}

int gpu_mmio_write(struct gpu *g, uint32_t offset, uint32_t value)
{
    g->mmio[offset / 4] = value;
    __sync_synchronize();
    return 0;
}
