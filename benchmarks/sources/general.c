#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { accounts = 65536 };
static HANDLE heap;

#ifndef GENERAL_PARALLEL
static unsigned char *read_input(void) {
    HANDLE file = CreateFileA("input.csv", GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    DWORD size = GetFileSize(file, NULL), got = 0;
    unsigned char *data = NULL;
    if (size != INVALID_FILE_SIZE) {
        data = HeapAlloc(heap, 0, (size_t)size + 1);
        if (data && (!ReadFile(file, data, size, &got, NULL) || got != size)) {
            HeapFree(heap, 0, data);
            data = NULL;
        }
        if (data) data[size] = 0;
    }
    CloseHandle(file);
    return data;
}

static int64_t aggregate(const unsigned char *data, int64_t *groups) {
    size_t i = 0;
    int64_t rejected = 0;
    while (data[i]) {
        int64_t account = 0, quantity = 0, price = 0;
        int good = 1;
        for (int field = 0; field < 3 && good; ++field) {
            int64_t value = 0;
            int digits = 0, negative = field == 1 && data[i] == '-';
            if (negative) ++i;
            int byte = data[i];
            while (byte >= '0' && byte <= '9' && digits < 7) {
                value = value * 10 + byte - '0';
                ++digits;
                byte = data[++i];
            }
            if (!digits) good = 0;
            if (field == 0) {
                account = value;
                if (account >= accounts) good = 0;
            } else if (field == 1) {
                quantity = negative ? -value : value;
                if (value > 10000) good = 0;
            } else {
                price = value;
                if (price > 1000000) good = 0;
            }
            if (field < 2) {
                if (byte == ',') ++i;
                else good = 0;
            }
        }
        if (data[i] == '\r' && data[i + 1] == '\n') ++i;
        if (data[i] != '\n' && data[i] != 0) good = 0;
        if (good) {
            size_t slot = (size_t)account * 3;
            ++groups[slot];
            groups[slot + 1] += quantity;
            groups[slot + 2] += quantity * price;
        } else {
            ++rejected;
            while (data[i] != '\n' && data[i] != 0) ++i;
        }
        if (data[i] == '\n') ++i;
    }
    return rejected;
}
#endif

typedef struct { char *data; size_t len, cap; } Report;

static int reserve(Report *report, size_t needed) {
    if (needed <= report->cap) return 1;
    size_t cap = report->cap;
    while (cap < needed) cap *= 2;
    char *data = HeapReAlloc(heap, 0, report->data, cap);
    if (!data) return 0;
    report->data = data;
    report->cap = cap;
    return 1;
}

static int append(Report *report, const char *text, size_t len) {
    if (!reserve(report, report->len + len + 1)) return 0;
    memcpy(report->data + report->len, text, len);
    report->len += len;
    return 1;
}

static int append_number(Report *report, int64_t value) {
    static const char pairs[] =
        "0001020304050607080910111213141516171819202122232425262728293031323334353637383940414243444546474849"
        "5051525354555657585960616263646566676869707172737475767778798081828384858687888990919293949596979899";
    if (!reserve(report, report->len + 24)) return 0;
    char *end = report->data + report->len + 24, *pos = end;
    uint64_t mag = value < 0 ? 0 - (uint64_t)value : (uint64_t)value;
    while (mag >= 100) {
        uint64_t quotient = mag / 100;
        pos -= 2;
        memcpy(pos, pairs + (mag - quotient * 100) * 2, 2);
        mag = quotient;
    }
    if (mag >= 10) {
        pos -= 2;
        memcpy(pos, pairs + mag * 2, 2);
    } else {
        *--pos = (char)('0' + mag);
    }
    if (value < 0) *--pos = '-';
    size_t len = (size_t)(end - pos);
    if (len <= 8) memcpy(report->data + report->len, pos, len);
    else memmove(report->data + report->len, pos, len);
    report->len += len;
    return 1;
}

static int report_header(Report *report, int64_t rejected) {
    static const char header[] = "\naccount,records,quantity,revenue_cents\n";
    return append(report, "rejected,", 9) && append_number(report, rejected) &&
           append(report, header, sizeof header - 1);
}

static int report_rows(Report *report, const int64_t *groups, int lo, int hi) {
    for (int i = lo; i < hi; ++i) {
        const int64_t *group = groups + i * 3;
        if (group[0]) {
            if (!reserve(report, report->len + 96)) return 0;
            if (!append_number(report, i)) return 0;
            report->data[report->len++] = ',';
            if (!append_number(report, group[0])) return 0;
            report->data[report->len++] = ',';
            if (!append_number(report, group[1])) return 0;
            report->data[report->len++] = ',';
            if (!append_number(report, group[2])) return 0;
            report->data[report->len++] = '\n';
        }
    }
    return 1;
}

static int save_report(const Report *report) {
    HANDLE file = CreateFileA("report.csv", GENERIC_WRITE, 0, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;
    DWORD wrote = 0;
    int ok = WriteFile(file, report->data, (DWORD)report->len, &wrote, NULL) &&
             wrote == report->len;
    CloseHandle(file);
    return ok;
}

#ifndef GENERAL_PARALLEL
static int write_report(const int64_t *groups, int64_t rejected) {
    Report report = {HeapAlloc(heap, HEAP_ZERO_MEMORY, 32), 0, 32};
    if (!report.data) return 0;
    int ok = report_header(&report, rejected) && report_rows(&report, groups, 0, accounts) &&
             save_report(&report);
    HeapFree(heap, 0, report.data);
    return ok;
}
#else
#include "general_parallel.h"
#endif

#ifndef GENERAL_PARALLEL
int main(void) {
    LARGE_INTEGER hz, start, read, parsed, end;
    heap = GetProcessHeap();
    if (!QueryPerformanceFrequency(&hz) || !QueryPerformanceCounter(&start)) return 1;
    unsigned char *input = read_input();
    if (!input) return 2;
    QueryPerformanceCounter(&read);
    int64_t *groups = HeapAlloc(heap, HEAP_ZERO_MEMORY, accounts * 3 * sizeof *groups);
    if (!groups) return 3;
    int64_t rejected = aggregate(input, groups);
    QueryPerformanceCounter(&parsed);
    if (!write_report(groups, rejected)) return 4;
    QueryPerformanceCounter(&end);
    printf("%lld\n%lld\n%lld\n%lld\n", hz.QuadPart, read.QuadPart - start.QuadPart,
           parsed.QuadPart - read.QuadPart, end.QuadPart - parsed.QuadPart);
    HeapFree(heap, 0, groups);
    HeapFree(heap, 0, input);
    return 0;
}
#endif
