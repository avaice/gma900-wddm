/*
 * gma9_log.c - keeps the driver's recent log lines in a nonpaged buffer
 * and writes them to the registry, so a bring-up machine without a
 * debugger can still show why the driver stopped:
 *
 *   HKLM\SYSTEM\CurrentControlSet\Services\gma9kmd\LastLog  (REG_MULTI_SZ)
 *
 * Copyright (c) 2026 the gma9 authors. MIT license.
 */
#include "gma9kmd.h"
#include <stdarg.h>
#include <ntstrsafe.h>

#define GMA9_LOGBUF_SIZE 16384

static CHAR       g_LogBuf[GMA9_LOGBUF_SIZE];
static ULONG      g_LogLen;
static ULONG      g_LogSeq;        /* bumped on every record */
static ULONG      g_LogFlushedSeq; /* g_LogSeq at the last flush */
static KSPIN_LOCK g_LogLock;       /* zero = initialized spin lock */

/* Callable at IRQL <= DISPATCH_LEVEL; ignored above (ISR). */
VOID Gma9LogRecord(ULONG lvl, PCSTR fmt, ...)
{
    CHAR line[200];
    size_t n = 0;
    va_list ap;
    KIRQL irql;

    if (KeGetCurrentIrql() > DISPATCH_LEVEL) {
        return;
    }
    line[0] = (lvl == GMA9_LOG_ERROR) ? 'E' : (lvl == GMA9_LOG_WARN) ? 'W' : 'I';
    line[1] = ' ';
    va_start(ap, fmt);
    (VOID)RtlStringCbVPrintfA(line + 2, sizeof(line) - 2, fmt, ap);
    va_end(ap);
    line[sizeof(line) - 1] = 0;
    (VOID)RtlStringCbLengthA(line, sizeof(line), &n);
    if (n == 0) {
        return;
    }

    KeAcquireSpinLock(&g_LogLock, &irql);
    if (g_LogLen + n > GMA9_LOGBUF_SIZE) {
        /* Drop the oldest half, cut at a line end. */
        ULONG cut = GMA9_LOGBUF_SIZE / 2;
        while (cut < g_LogLen && g_LogBuf[cut - 1] != '\n') {
            cut++;
        }
        RtlMoveMemory(g_LogBuf, g_LogBuf + cut, g_LogLen - cut);
        g_LogLen -= cut;
    }
    if (g_LogLen + n <= GMA9_LOGBUF_SIZE) {
        RtlCopyMemory(g_LogBuf + g_LogLen, line, n);
        g_LogLen += (ULONG)n;
    }
    g_LogSeq++;
    KeReleaseSpinLock(&g_LogLock, irql);
}

/* Before the first LastLog of this boot overwrites it, keep the previous
 * boot's log as PrevLog: after a dark screen the log is usually collected
 * from the next boot. PASSIVE_LEVEL. */
static VOID Gma9LogKeepPrevious(VOID)
{
    static BOOLEAN done;
    UNICODE_STRING path, name;
    OBJECT_ATTRIBUTES oa;
    HANDLE key;
    ULONG len = 0;
    PKEY_VALUE_PARTIAL_INFORMATION info;
    NTSTATUS st;

    if (done) return;
    done = TRUE;
    RtlInitUnicodeString(&path, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\gma9kmd");
    RtlInitUnicodeString(&name, L"LastLog");
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&key, KEY_QUERY_VALUE, &oa))) return;
    st = ZwQueryValueKey(key, &name, KeyValuePartialInformation, NULL, 0, &len);
    if ((st == STATUS_BUFFER_TOO_SMALL || st == STATUS_BUFFER_OVERFLOW) && len && len < 256 * 1024) {
        info = (PKEY_VALUE_PARTIAL_INFORMATION)ExAllocatePoolWithTag(PagedPool, len, GMA9_POOL_TAG);
        if (info != NULL) {
            if (NT_SUCCESS(ZwQueryValueKey(key, &name, KeyValuePartialInformation, info, len, &len)) &&
                info->Type == REG_MULTI_SZ) {
                (VOID)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"gma9kmd", L"PrevLog",
                                            REG_MULTI_SZ, info->Data, info->DataLength);
            }
            ExFreePoolWithTag(info, GMA9_POOL_TAG);
        }
    }
    ZwClose(key);
}

/* PASSIVE_LEVEL only. Writes the buffer as one string per line. */
static VOID Gma9LogWrite(BOOLEAN snapshot)
{
    PWCHAR w;
    ULONG i, o = 0, seq;
    KIRQL irql;
    SIZE_T cb = (GMA9_LOGBUF_SIZE + 2) * sizeof(WCHAR);

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || (!snapshot && g_LogSeq == g_LogFlushedSeq)) {
        return;
    }
    if (!snapshot) Gma9LogKeepPrevious();
    w = (PWCHAR)ExAllocatePoolWithTag(NonPagedPool, cb, GMA9_POOL_TAG);
    if (w == NULL) {
        return;
    }

    KeAcquireSpinLock(&g_LogLock, &irql);
    for (i = 0; i < g_LogLen; i++) {
        CHAR c = g_LogBuf[i];
        if (c == '\n' || c == '\r') {
            if (o > 0 && w[o - 1] != 0) {
                w[o++] = 0;          /* end of one line */
            }
        } else {
            w[o++] = (WCHAR)(UCHAR)c;
        }
    }
    seq = g_LogSeq;
    KeReleaseSpinLock(&g_LogLock, irql);

    if (o == 0 || w[o - 1] != 0) {
        w[o++] = 0;
    }
    w[o++] = 0;                      /* REG_MULTI_SZ terminator */

    if (NT_SUCCESS(RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"gma9kmd",
                   snapshot ? L"BootTrace" : L"LastLog", REG_MULTI_SZ,
                   w, o * sizeof(WCHAR))) && !snapshot) {
        g_LogFlushedSeq = seq;
    }
    ExFreePoolWithTag(w, GMA9_POOL_TAG);
}

VOID Gma9LogFlush(VOID)
{
    Gma9LogWrite(FALSE);
}

VOID Gma9LogSnapshot(VOID)
{
    Gma9LogWrite(TRUE);
}
