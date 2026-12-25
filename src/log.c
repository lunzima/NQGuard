// SPDX-License-Identifier: LGPL-3.0-or-later
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>

#include "config.h"
#include "log.h"

#define LOG_MAX_BYTES (2 * 1024 * 1024)
#define LOG_OLD_PATH NQGUARD_LOG_PATH ".old"

static FILE *g_log;
static int g_console;
static int g_file_enabled;
static CRITICAL_SECTION g_lock;
static INIT_ONCE g_lock_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK InitLock(PINIT_ONCE once, PVOID param, PVOID *context)
{
    InitializeCriticalSection(&g_lock);
    return TRUE;
}

static void EnsureLock(void)
{
    InitOnceExecuteOnce(&g_lock_once, InitLock, NULL, NULL);
}

static void LogOpenFile(void)
{
    HANDLE h;
    LARGE_INTEGER size;
    int oversized = 0;

    if (g_log)
        return;
    h = CreateFileA(NQGUARD_LOG_PATH, GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        if (GetFileSizeEx(h, &size) && size.QuadPart > LOG_MAX_BYTES)
            oversized = 1;
        CloseHandle(h);
    }
    if (oversized && !MoveFileExA(NQGUARD_LOG_PATH, LOG_OLD_PATH, MOVEFILE_REPLACE_EXISTING))
        return;
    g_log = fopen(NQGUARD_LOG_PATH, "a");
}

static void LogRotateIfNeeded(void)
{
    long pos;

    if (!g_log)
        return;
    pos = ftell(g_log);
    if (pos < 0 || pos <= LOG_MAX_BYTES)
        return;
    fclose(g_log);
    g_log = NULL;
    if (!MoveFileExA(NQGUARD_LOG_PATH, LOG_OLD_PATH, MOVEFILE_REPLACE_EXISTING))
        return;
    g_log = fopen(NQGUARD_LOG_PATH, "a");
}

void LogOpen(void)
{
    EnsureLock();
    EnterCriticalSection(&g_lock);
    CreateDirectoryA(NQGUARD_DATA_DIR, NULL);
    if (g_file_enabled)
        LogOpenFile();
    LeaveCriticalSection(&g_lock);
}

void LogClose(void)
{
    EnsureLock();
    EnterCriticalSection(&g_lock);
    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
    LeaveCriticalSection(&g_lock);
}

void LogSetConsole(int enabled)
{
    EnsureLock();
    EnterCriticalSection(&g_lock);
    g_console = enabled;
    LeaveCriticalSection(&g_lock);
}

void LogSetFileEnabled(int enabled)
{
    EnsureLock();
    EnterCriticalSection(&g_lock);
    if (enabled != g_file_enabled) {
        g_file_enabled = enabled;
        if (!enabled) {
            if (g_log) {
                fclose(g_log);
                g_log = NULL;
            }
        } else {
            LogOpenFile();
        }
    }
    LeaveCriticalSection(&g_lock);
}

void Logf(const char *fmt, ...)
{
    SYSTEMTIME t;
    va_list ap;

    EnsureLock();
    EnterCriticalSection(&g_lock);
    if (g_file_enabled && !g_log)
        LogOpenFile();
    LogRotateIfNeeded();
    GetLocalTime(&t);
    if (g_log) {
        fprintf(g_log, "%04u-%02u-%02u %02u:%02u:%02u.%03u ",
                t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fputc('\n', g_log);
        fflush(g_log);
    }
    if (g_console) {
        printf("%04u-%02u-%02u %02u:%02u:%02u.%03u ",
               t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        va_start(ap, fmt);
        vprintf(fmt, ap);
        va_end(ap);
        putchar('\n');
        fflush(stdout);
    }
    LeaveCriticalSection(&g_lock);
}
