// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-11.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* The real-time clock: sceRtc. Extracted from hle.c on 2026-10-31 (#307). */

#include "hle_internal.h"
#include "ge_scene.h"

static int rtc_read_u64(uint32_t addr, uint64_t *out) {
    if (!addr || !out || !sr_guest_span_readable(addr, 8u)) return 0;
    *out = (uint64_t)MEM_R32(addr) | ((uint64_t)MEM_R32(addr + 4u) << 32);
    return 1;
}

typedef struct {
    uint32_t year, month, day, hour, minute, second, microsecond;
} RtcDateTime;

static int rtc_is_leap(uint32_t year) {
    return (year % 4u == 0u) && (year % 100u != 0u || year % 400u == 0u);
}
static uint32_t rtc_days_in_month(uint32_t year, uint32_t month) {
    static const uint8_t days[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
    if (month < 1u || month > 12u) return 0;
    return days[month - 1u] + (month == 2u && rtc_is_leap(year));
}
static int rtc_read_datetime(uint32_t addr, RtcDateTime *out) {
    if (!addr || !out || !sr_guest_span_readable(addr, 16u)) return -1;
    out->year = MEM_R16(addr + 0u); out->month = MEM_R16(addr + 2u);
    out->day = MEM_R16(addr + 4u); out->hour = MEM_R16(addr + 6u);
    out->minute = MEM_R16(addr + 8u); out->second = MEM_R16(addr + 10u);
    out->microsecond = MEM_R32(addr + 12u);
    if (out->year < 1u || out->year > 9999u) return -1; /* PSP_TIME_INVALID_YEAR */
    if (out->month < 1u || out->month > 12u) return -2;
    if (out->day < 1u || out->day > rtc_days_in_month(out->year, out->month)) return -3;
    if (out->hour > 23u) return -4;
    if (out->minute > 59u) return -5;
    if (out->second > 59u) return -6;
    if (out->microsecond > 999999u) return -7;
    return 0;
}
static int rtc_write_datetime(uint32_t addr, const RtcDateTime *value) {
    if (!addr || !value || !sr_guest_span_writable(addr, 16u)) return 0;
    MEM_W16(addr + 0u, (uint16_t)value->year); MEM_W16(addr + 2u, (uint16_t)value->month);
    MEM_W16(addr + 4u, (uint16_t)value->day); MEM_W16(addr + 6u, (uint16_t)value->hour);
    MEM_W16(addr + 8u, (uint16_t)value->minute); MEM_W16(addr + 10u, (uint16_t)value->second);
    MEM_W32(addr + 12u, value->microsecond);
    return 1;
}
/* PSP RTC ticks are microseconds since 0001-01-01 in the proleptic Gregorian calendar. */
static uint64_t rtc_datetime_to_tick(const RtcDateTime *value) {
    uint64_t y = value->year - 1u;
    uint64_t days = y * 365u + y / 4u - y / 100u + y / 400u;
    for (uint32_t month = 1; month < value->month; month++)
        days += rtc_days_in_month(value->year, month);
    days += value->day - 1u;
    uint64_t seconds = ((days * 24u + value->hour) * 60u + value->minute) * 60u + value->second;
    return seconds * 1000000u + value->microsecond;
}
/* PSP tick->date conversion covers the FULL u64 tick range: PSPAutotests
 * tests/rtc/arithmetic.expected prints years 60267, 38202, 10000 and 26003
 * written through sceRtcSetTick for wrapped/extreme ticks, so there is no
 * year>9999 rejection here -- the fields are written with natural truncation
 * into the pspTime u16/u32 widths, exactly like the firmware. */
static int rtc_tick_to_datetime(uint64_t tick, RtcDateTime *out) {
    if (!out) return -1;
    uint64_t total_seconds = tick / 1000000u;
    uint64_t days = total_seconds / 86400u;
    uint64_t day_seconds = total_seconds % 86400u;
    uint64_t n400 = days / 146097u; days %= 146097u;
    uint64_t n100 = days / 36524u; if (n100 > 3u) n100 = 3u; days -= n100 * 36524u;
    uint64_t n4 = days / 1461u; days %= 1461u;
    uint64_t n1 = days / 365u; if (n1 > 3u) n1 = 3u; days -= n1 * 365u;
    uint64_t year = 1u + n400 * 400u + n100 * 100u + n4 * 4u + n1;
    uint32_t month = 1u;
    while (month <= 12u) {
        uint32_t dim = rtc_days_in_month((uint32_t)year, month);
        if (days < dim) break;
        days -= dim; month++;
    }
    out->year = (uint32_t)year; out->month = month; out->day = (uint32_t)days + 1u;
    out->hour = (uint32_t)(day_seconds / 3600u);
    out->minute = (uint32_t)((day_seconds / 60u) % 60u);
    out->second = (uint32_t)(day_seconds % 60u);
    out->microsecond = (uint32_t)(tick % 1000000u);
    return 0;
}

/* FAT records local civil time. Keep the same zone and daylight saving as sceRtc. */
int rtc_read_file_time(uint32_t addr, int64_t *seconds) {
    RtcDateTime t;
    if (rtc_read_datetime(addr, &t) || t.year < 1980u || t.year > 2107u) return 0;
    t.second &= ~1u;
    *seconds = (int64_t)((rtc_datetime_to_tick(&t) - RTC_UNIX_EPOCH_TICK) / 1000000u)
               - psp_profile_local_offset_minutes(NULL, NULL) * 60;
    return 1;
}

void rtc_write_file_time(uint32_t addr, int64_t seconds, int date_only) {
    /* Check the host range before adding the offset or converting to microseconds. */
    RtcDateTime t = {0};
    if (seconds >= -62135596800LL && seconds <= 253402300799LL) {
        seconds += psp_profile_local_offset_minutes(NULL, NULL) * 60;
        if (seconds >= -62135596800LL && seconds <= 253402300799LL)
            rtc_tick_to_datetime((uint64_t)(seconds + 62135596800LL) * 1000000u, &t);
    }
    if (date_only) t.hour = t.minute = t.second = 0;
    else t.second &= ~1u;
    rtc_write_datetime(addr, &t);
}

static int rtc_add_offset(uint64_t tick, int64_t minutes, uint64_t *out) {
    if (!out) return 0;
    int64_t delta = (int64_t)minutes * 60ll * 1000000ll;
    if (delta >= 0) {
        if (tick > UINT64_MAX - (uint64_t)delta) return 0;
        *out = tick + (uint64_t)delta;
    } else {
        uint64_t magnitude = (uint64_t)(-delta);
        if (tick < magnitude) return 0;
        *out = tick - magnitude;
    }
    return 1;
}
/* sceRtcGetCurrentClock[LocalTime] accepts every int32 timezone offset and
 * returns success (PSPAutotests tests/rtc/rtc.expected: 0, +13, +60, -60,
 * -600000, INT_MAX and -INT_MAX all print 00000000).  The offset is applied in
 * well-defined modulo-2^64 arithmetic -- the firmware's own u64 tick shape
 * (arithmetic.expected wraps to years 60267/38202 on negative overrun) -- so
 * an offset that crosses year 1 wraps instead of failing.  ConvertUtcToLocal
 * keeps the checked rtc_add_offset above because its overflow contract is not
 * autotest-verified; only the current-clock path uses the wrap form. */
static void rtc_add_offset_wrap(uint64_t tick, int64_t minutes, uint64_t *out) {
    int64_t delta = (int64_t)minutes * 60ll * 1000000ll;
    *out = tick + (uint64_t)delta;   /* defined modulo 2^64 for both signs */
}
/* PPSSPP-derived, not PSP-measured. hrydgard/ppsspp 5116eb3416142fde2efa8252701d5e893cb9bbe8,
 * sceRtc.cpp, sceRtcGetAccumulativeTime and both entries in sceRtc. */
static uint32_t h_RtcGetAccumulativeTime(CpuState *s) {
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceRtcGetAccumulativeTime and "
                        "sceRtcGetAccumlativeTime use the current tick\n");
    }
    const uint64_t tick = rtc_now_tick();
    s->r[3] = (uint32_t)(tick >> 32);
    return (uint32_t)tick;
}

static uint32_t h_RtcGetCurrentTick(CpuState *s) {
    (void)s;
    return rtc_write_u64(A0, rtc_now_tick()) ? 0u : RTC_ILLEGAL_ADDR;
}
static uint32_t h_RtcGetTick(CpuState *s) {
    (void)s;
    if (!A0 || !A1) return RTC_ILLEGAL_ADDR;
    if (!sr_guest_span_readable(A0, 16u)) return RTC_ILLEGAL_ADDR;
    RtcDateTime value;
    int valid = rtc_read_datetime(A0, &value);
    /* PSPAutotests tests/rtc/convert.expected: "Min year: 800001fe" and
     * "Year overflow: 800001fe" -- an invalid date reports
     * SCE_KERNEL_ERROR_INVALID_VALUE and leaves the output tick untouched
     * (the tick printed after the failure is the previous success). */
    if (valid != 0) return RTC_INVALID_VALUE;
    if (!sr_guest_span_writable(A1, 8u)) return RTC_ILLEGAL_ADDR;
    return rtc_write_u64(A1, rtc_datetime_to_tick(&value)) ? 0u : RTC_ILLEGAL_ADDR;
}
static uint32_t h_RtcSetTick(CpuState *s) {
    (void)s;
    if (!A0 || !A1) return RTC_ILLEGAL_ADDR;
    uint64_t tick;
    if (!rtc_read_u64(A1, &tick)) return RTC_ILLEGAL_ADDR;
    RtcDateTime value;
    /* Any u64 tick converts; extreme/wrapped values truncate into the pspTime
     * field widths (PSPAutotests arithmetic.expected, checkSetTick). */
    rtc_tick_to_datetime(tick, &value);
    return rtc_write_datetime(A0, &value) ? 0u : RTC_ILLEGAL_ADDR;
}
/* sceRtcGetWin32FileTime(pspTime *in, u64 *out): convert from the PSP Gregorian
 * epoch to Windows' 1601 epoch and 100 ns units.
 *
 * PSPAutotests tests/rtc/convert.expected defines the failure contract:
 *   - "NULL filetime: -1337 (800001fe)"    invalid out pointer -> 0x800001fe, no write
 *   - "Zeroed time: 0 (800001fe)"          year 0             -> 0x800001fe, out := 0
 *   - "1600 January 01: 0 (800001fe)"      pre-1601 tick      -> 0x800001fe, out := 0
 *   - "Arbitrary date/time: 127779156600000010 (00000000)" -- 2005-11-31 is
 *     ACCEPTED (day 31 in a 30-day month) and converts with carry arithmetic,
 *     so this path does NOT run the strict days-in-month validator.  Only the
 *     year bound (1..9999) is checked here; the epoch bound below rejects
 *     everything before 1601-01-01.  On failure the output is written as 0. */
static uint32_t h_RtcGetWin32FileTime(CpuState *s) {
    (void)s;
    if (!A0 || !A1) return RTC_INVALID_VALUE;
    if (!sr_guest_span_readable(A0, 16u)) return RTC_INVALID_VALUE;
    if (!sr_guest_span_writable(A1, 8u)) return RTC_INVALID_VALUE;
    RtcDateTime value;
    value.year = MEM_R16(A0 + 0u); value.month = MEM_R16(A0 + 2u);
    value.day = MEM_R16(A0 + 4u); value.hour = MEM_R16(A0 + 6u);
    value.minute = MEM_R16(A0 + 8u); value.second = MEM_R16(A0 + 10u);
    value.microsecond = MEM_R32(A0 + 12u);
    if (value.year < 1u || value.year > 9999u) {
        MEM_W32(A1, 0u); MEM_W32(A1 + 4u, 0u);
        return RTC_INVALID_VALUE;
    }
    /* Component lower bounds are part of the declared contract (psprtc.h
     * pspRtcCheckValidErrors: PSP_TIME_INVALID_MONTH / _DAY document the
     * ranges), but the measured corpus pins only the year bound for this
     * path, and month 0/13 or day 0 left unchecked reaches rtc_datetime_to_tick()
     * unchallenged: `day - 1` underflows to a modular garbage tick and an
     * empty or full month sum can return a fabricated success.  Fail closed
     * with this function's measured invalid-input class (convert.expected
     * "Zeroed time: 0 (800001fe)", output written 0) until firmware behavior
     * for these fields is measured.  The day-in-month UPPER bound stays
     * unchecked on purpose: convert.expected measures 2005-11-31 accepted
     * (a 31st in a 30-day month), so only the lower bound is enforced here. */
    if (value.month < 1u || value.month > 12u || value.day < 1u) {
        MEM_W32(A1, 0u); MEM_W32(A1 + 4u, 0u);
        return RTC_INVALID_VALUE;
    }
    uint64_t tick = rtc_datetime_to_tick(&value);
    if (tick < RTC_FILETIME_EPOCH_TICK) {
        MEM_W32(A1, 0u); MEM_W32(A1 + 4u, 0u);
        return RTC_INVALID_VALUE;
    }
    uint64_t delta = tick - RTC_FILETIME_EPOCH_TICK;
    if (delta > UINT64_MAX / 10u) {
        MEM_W32(A1, 0u); MEM_W32(A1 + 4u, 0u);
        return RTC_INVALID_VALUE;
    }
    return rtc_write_u64(A1, delta * 10u) ? 0u : RTC_INVALID_VALUE;
}
/* A guest access an HLE handler makes where its PSP counterpart has no pointer check and
 * takes a bus error inside the system module. A user program cannot recover from that on the
 * PSP, so the runtime does not turn it into an error code the program could read: the access
 * is recorded as out of range (sr_oor), the fault goes to the flight recorder as a fault
 * exception (MIPS ExcCode 7, data bus error, with the faulting guest address), and the run
 * stops the way an unregistered import stops it, with its own exit status. The executable
 * harness counts the fault and returns instead, so a test can assert it. */
#define HLE_GUEST_FAULT_EXIT 10
#define HLE_GUEST_FAULT_EXC_DBE 7u
#ifdef SR_HLE_THREAD_SELFTEST
static uint32_t s_hle_guest_fault_count, s_hle_guest_fault_addr;
uint32_t sr_hle_test_guest_fault_count(void) { return s_hle_guest_fault_count; }
uint32_t sr_hle_test_guest_fault_addr(void) { return s_hle_guest_fault_addr; }
void sr_hle_test_guest_fault_reset(void) { s_hle_guest_fault_count = 0u; s_hle_guest_fault_addr = 0u; }
#endif
static void hle_guest_fault(CpuState *s, const char *name, uint32_t addr, int store) {
    sr_oor(addr, 0u, store);
    fprintf(stderr, "HLE: guest fault: %s %s guest 0x%08x; the PSP faults inside the module here, "
                    "so the run stops\n", name, store ? "wrote" : "read", addr);
    sr_flight_fault(SR_FLIGHT_KIND_FAULT_EXCEPTION, s->pc, HLE_GUEST_FAULT_EXC_DBE, addr);
#ifdef SR_HLE_THREAD_SELFTEST
    s_hle_guest_fault_count++;
    s_hle_guest_fault_addr = addr;
#else
    if (sr_sched_on) sr_run_end(HLE_GUEST_FAULT_EXIT, "guest_fault", "a guest fault stopped the run");
    longjmp(g_hle_jmp, 1);
#endif
}

/* sceRtcGetTime64_t(const pspTime *date, u64 *time): the date as seconds since
 * 1970-01-01 00:00:00. Measured on a PSP-3000, firmware 6.61, 2026-10-24:
 *   - valid dates convert and return 0;
 *   - year 1 and any date before 1970 return 0x800001FE;
 *   - month 13, day 32, February 30 and hour 24 are not rejected: they return 0 and
 *     normalise, carrying into the next year, month or day;
 *   - a NULL output pointer returns 0 without a fault;
 *   - a NULL date pointer faults inside the module (it has no check), so it takes the
 *     guest-fault stop above, as does any date span that is not readable.
 * Carrying is modelled as calendar arithmetic: months past 12 move into the following
 * years, and the day, hour, minute, second and microsecond fields add linearly through
 * rtc_datetime_to_tick(). The measurement records the return codes and that these
 * dates normalise; the exact seconds for them are this arithmetic. The all-zero date returns 0
 * and writes 0x9a2ec10a00 (PSP-RTC-ZERO-001, 2026-12-31). Any other date with a year, month or
 * day of 0 is UNMEASURED and refused with 0x800001FE rather than converted. On a refusal
 * the output is not written (also UNMEASURED); a non-NULL output span that is not
 * writable takes the guest-fault stop, as the module would store through it. */
static uint32_t h_RtcGetTime64_t(CpuState *s) {
    /* NULL is tested on its own: the guest arena backs low physical addresses, so the span
     * check alone would read a date from address 0 where the PSP faults. */
    if (!A0 || !sr_guest_span_readable(A0, 16u)) {
        hle_guest_fault(s, "sceRtcGetTime64_t", A0, 0);
        return 0u;
    }
    RtcDateTime value;
    value.year = MEM_R16(A0 + 0u); value.month = MEM_R16(A0 + 2u);
    value.day = MEM_R16(A0 + 4u); value.hour = MEM_R16(A0 + 6u);
    value.minute = MEM_R16(A0 + 8u); value.second = MEM_R16(A0 + 10u);
    value.microsecond = MEM_R32(A0 + 12u);
    uint64_t seconds = 0x9a2ec10a00ull;   /* the all-zero date */
    if ((value.year | value.month | value.day | value.hour | value.minute | value.second | value.microsecond) != 0u) {
        if (value.year < 1u || value.month < 1u || value.day < 1u) return RTC_INVALID_VALUE;
        value.year += (value.month - 1u) / 12u;
        value.month = (value.month - 1u) % 12u + 1u;
        const uint64_t tick = rtc_datetime_to_tick(&value);
        if (tick < RTC_UNIX_EPOCH_TICK) return RTC_INVALID_VALUE;
        seconds = (tick - RTC_UNIX_EPOCH_TICK) / 1000000u;
    }
    if (!A1) return 0u;
    if (!sr_guest_span_writable(A1, 8u)) {
        hle_guest_fault(s, "sceRtcGetTime64_t", A1, 1);
        return 0u;
    }
    return rtc_write_u64(A1, seconds) ? 0u : RTC_ILLEGAL_ADDR;
}
/* sceRtcGetTime_t(const pspTime *date, u32 *time): the date as seconds since 1970-01-01 00:00:00,
 * the microseconds dropped, written as one 32-bit word. Measured on a PSP by pspautotests
 * tests/rtc/convert.expected (rev 2ed7c9c5, checkRtcGetTime_t): 2012-09-20 07:12:15.000500
 * returns 0 and writes 1348125135, the same seconds sceRtcGetTime64_t gives for that date.
 * PSP-measured 2026-11-17 (PSP-3000, PSP-SAFE-SCALAR-001; docs/HARDWARE_ORACLE.md), eleven dates,
 * each with a microsecond field of 0, the word after the output untouched in every cell:
 *   - rtc-time-1601 and rtc-time-1969: 1601-01-01 00:00:00 and 1969-12-31 23:59:59 return
 *     0x800001fe and write 0. Only those two dates were measured. A valid date between them takes
 *     the same answer: that is this runtime's rule, not a measurement, and it rests on the
 *     seconds count being monotone in the date with one answer at both ends.
 *   - rtc-time-2106-past and rtc-time-9999: 2106-02-07 06:28:16, the first second past 32 bits,
 *     and 9999-12-31 23:59:59 return 0x800001fe and write 0x7fffffff. Only those two dates were
 *     measured; a valid date between them takes the same answer on the same ground.
 *   - seven dates with one field out of range return 0 and write the seconds below, which are
 *     what the fields give when a month of 0 reads as January, a month of 13 as December and
 *     every other field is added as it stands. They are answered as exact dates (rtc_time_t_cell):
 *     the same out-of-range field at any other date is not measured.
 * PSP-measured 2026-12-31 (PSP-3000, PSP-RTC-ZERO-001), four empty dates, answered as exact dates
 * too: 0-0-0, 0-1-1 and 1-0-0 at midnight and 0-0-0 12:34:56 return 0x800001fe and write 0x7fffffff.
 * Each of these still stops the run by name: every other date with a field out of range (a
 * year outside 1..9999 among them), a valid date before 1601, and a NULL or unmapped pointer.
 * Valid dates from 2038-01-19 03:14:08 to 2106-02-07 06:28:15 keep the conversion they had: where
 * in that range the PSP begins to refuse is not measured. */
static int rtc_time_t_cell(uint32_t year, uint32_t month, uint32_t day, uint32_t hour, uint32_t minute,
                           uint32_t second, uint32_t microsecond, uint32_t *seconds, uint32_t *result) {
    static const struct { uint16_t year, month, day, hour, minute, second; uint32_t seconds, result; } cells[] = {
        { 2024, 0, 10, 0, 0, 0, 0x659dde00u, 0u },    /* rtc-time-month-0 */
        { 2024, 13, 1, 0, 0, 0, 0x674ba700u, 0u },    /* rtc-time-month-13 */
        { 2024, 1, 0, 0, 0, 0, 0x6590af00u, 0u },     /* rtc-time-day-0 */
        { 2024, 1, 32, 0, 0, 0, 0x65badf00u, 0u },    /* rtc-time-day-32 */
        { 2024, 2, 30, 0, 0, 0, 0x65e11a80u, 0u },    /* rtc-time-feb-30 */
        { 2024, 1, 1, 24, 0, 0, 0x65935200u, 0u },    /* rtc-time-hour-24 */
        { 2024, 1, 1, 0, 0, 60, 0x659200bcu, 0u },    /* rtc-time-second-60 */
        { 0, 0, 0, 0, 0, 0, 0x7fffffffu, RTC_INVALID_VALUE },      /* rtc-time-zero */
        { 0, 1, 1, 0, 0, 0, 0x7fffffffu, RTC_INVALID_VALUE },      /* rtc-time-zero-year */
        { 1, 0, 0, 0, 0, 0, 0x7fffffffu, RTC_INVALID_VALUE },      /* rtc-time-year-one */
        { 0, 0, 0, 12, 34, 56, 0x7fffffffu, RTC_INVALID_VALUE },   /* rtc-time-zero-hms */
    };
    if (microsecond != 0u) return 0;
    for (size_t i = 0; i < sizeof cells / sizeof cells[0]; i++) {
        if (cells[i].year == year && cells[i].month == month && cells[i].day == day &&
            cells[i].hour == hour && cells[i].minute == minute && cells[i].second == second) {
            *seconds = cells[i].seconds;
            *result = cells[i].result;
            return 1;
        }
    }
    return 0;
}
static uint32_t h_RtcGetTime_t(CpuState *s) {
    if (!A0 || !sr_guest_span_readable(A0, 16u))
        return hle_unmodelled_stop("sceRtcGetTime_t", "with an unreadable date 0x%08x is not measured", A0);
    if (!A1 || !sr_guest_span_writable(A1, 4u))
        return hle_unmodelled_stop("sceRtcGetTime_t", "with an unwritable output 0x%08x is not measured", A1);
    const uint32_t year = MEM_R16(A0 + 0u), month = MEM_R16(A0 + 2u), day = MEM_R16(A0 + 4u);
    const uint32_t hour = MEM_R16(A0 + 6u), minute = MEM_R16(A0 + 8u), second = MEM_R16(A0 + 10u);
    const uint32_t microsecond = MEM_R32(A0 + 12u);
    if (year < 1u || year > 9999u || month < 1u || month > 12u || day < 1u ||
        day > rtc_days_in_month(year, month) || hour > 23u || minute > 59u || second > 59u ||
        microsecond > 999999u) {
        uint32_t measured, result;
        if (!rtc_time_t_cell(year, month, day, hour, minute, second, microsecond, &measured, &result))
            return hle_unmodelled_stop("sceRtcGetTime_t", "with a field out of range (%u-%u-%u %u:%u:%u, "
                                       "microsecond %u) is not measured",
                                       year, month, day, hour, minute, second, microsecond);
        MEM_W32(A1, measured);
        return result;
    }
    const RtcDateTime date = { year, month, day, hour, minute, second, 0u };
    const int64_t seconds = (int64_t)(rtc_datetime_to_tick(&date) / 1000000u) -
                            (int64_t)(RTC_UNIX_EPOCH_TICK / 1000000u);
    if (seconds < 0) {
        if (year < 1601u)
            return hle_unmodelled_stop("sceRtcGetTime_t", "with a date before 1601 is not measured");
        MEM_W32(A1, 0u);
        return RTC_INVALID_VALUE;
    }
    if (seconds > (int64_t)UINT32_MAX) {
        MEM_W32(A1, 0x7fffffffu);
        return RTC_INVALID_VALUE;
    }
    MEM_W32(A1, (uint32_t)seconds);
    return 0;
}
/* sceRtcSetTime_t(pspTime *date, u32 time) and sceRtcSetTime64_t(pspTime *date, u64 time): the date a
 * number of seconds after 1970-01-01 00:00:00, microseconds 0. PSPAutotests tests/rtc/convert.expected
 * (rev 49ed32cd, recorded on a PSP, checkRtcSetTime_t): 0, 2006054656 and 1348125135 seconds give
 * 1970-01-01, 2033-07-27 05:24:16 and 2012-09-20 07:12:15; the 64-bit form gives 3939-01-01 for
 * 62135596800, and 62135596800000000 wraps modulo 2^64 ticks to year 26003, so the arithmetic is the
 * plain tick one. Not measured, so each stops the run by name: a 32-bit time from 0x80000000 up (the
 * recording does not show whether it is signed) and a NULL or unmapped date. */
static uint32_t rtc_set_seconds(const char *name, uint32_t date, uint64_t seconds) {
    if (!date || !sr_guest_span_writable(date, 16u))
        return hle_unmodelled_stop(name, "with an unwritable date 0x%08x is not measured", date);
    RtcDateTime value;
    rtc_tick_to_datetime(seconds * 1000000u + RTC_UNIX_EPOCH_TICK, &value);
    return rtc_write_datetime(date, &value) ? 0u : RTC_ILLEGAL_ADDR;
}
static uint32_t h_RtcSetTime_t(CpuState *s) {
    if (A1 > INT32_MAX)
        return hle_unmodelled_stop("sceRtcSetTime_t", "with time 0x%08x, past 2038-01-19, is not measured", A1);
    return rtc_set_seconds("sceRtcSetTime_t", A0, A1);
}
static uint32_t h_RtcSetTime64_t(CpuState *s) {
    return rtc_set_seconds("sceRtcSetTime64_t", A0, (uint64_t)A2 | ((uint64_t)A3 << 32));
}
/* sceRtcSetDosTime(pspTime *date, u32 dosTime): the MS-DOS date and time fields as they stand, seconds
 * doubled. PSPAutotests tests/rtc/convert.expected (rev 49ed32cd, recorded on a PSP, checkRtcSetDosTime):
 * ten values return 0, month 0, day 0 and hour 24 included. A NULL or unmapped date is not measured. */
static uint32_t h_RtcSetDosTime(CpuState *s) {
    const uint32_t dos = A1;
    if (!A0 || !sr_guest_span_writable(A0, 16u))
        return hle_unmodelled_stop("sceRtcSetDosTime", "with an unwritable date 0x%08x is not measured", A0);
    const RtcDateTime value = { 1980u + (dos >> 25), (dos >> 21) & 15u, (dos >> 16) & 31u,
                                (dos >> 11) & 31u, (dos >> 5) & 63u, (dos & 31u) * 2u, 0u };
    return rtc_write_datetime(A0, &value) ? 0u : RTC_ILLEGAL_ADDR;
}
/* sceRtcGetDosTime(const pspTime *date, u32 *dosTime): the reverse. PSPAutotests
 * tests/rtc/convert.expected (rev 49ed32cd, recorded on a PSP, checkRtcGetDosTime): 2107-09-11 24:00:00
 * returns 0 and writes 0xff2bc000, and years 1979 and 2108 return -1. What those two write is not in
 * the recording: PPSSPP-derived, not PSP-measured (hrydgard/ppsspp
 * 6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655, Core/HLE/sceRtc.cpp, sceRtcGetDosTime), 0 below 1980 and
 * 0xff9fbf7d from 2108. A field wider than its bits and a NULL or unmapped pointer are not measured
 * and stop the run by name. */
static uint32_t h_RtcGetDosTime(CpuState *s) {
    static int noted;
    if (!A0 || !sr_guest_span_readable(A0, 16u) || !A1 || !sr_guest_span_writable(A1, 4u))
        return hle_unmodelled_stop("sceRtcGetDosTime", "with date 0x%08x and output 0x%08x is not measured", A0, A1);
    const uint32_t year = MEM_R16(A0), month = MEM_R16(A0 + 2u), day = MEM_R16(A0 + 4u);
    const uint32_t hour = MEM_R16(A0 + 6u), minute = MEM_R16(A0 + 8u), second = MEM_R16(A0 + 10u);
    if (year < 1980u || year > 2107u) {
        /* The all-zero date's answer is measured (PSP-RTC-ZERO-001). */
        if (!noted && (year | month | day | hour | minute | second | MEM_R32(A0 + 12u)) != 0u) {
            noted = 1;
            fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceRtcGetDosTime's output for a year "
                            "outside 1980-2107\n");
        }
        MEM_W32(A1, year < 1980u ? 0u : 0xff9fbf7du);
        return 0xffffffffu;
    }
    if (month > 15u || day > 31u || hour > 31u || minute > 63u || second > 63u)
        return hle_unmodelled_stop("sceRtcGetDosTime", "with a field out of range (%u-%u-%u %u:%u:%u) is not "
                                   "measured", year, month, day, hour, minute, second);
    MEM_W32(A1, ((year - 1980u) << 25) | (month << 21) | (day << 16) | (hour << 11) | (minute << 5) | (second >> 1));
    return 0u;
}
/* sceRtcSetWin32FileTime(pspTime *date, u64 filetime): 100 ns units from 1601-01-01. PSPAutotests
 * tests/rtc/convert.expected (rev 49ed32cd, recorded on a PSP, checkRtcSetWin32FileTime): 0 is
 * 1601-01-01 and 127779156600000010 is 2005-12-01 13:01:00.000001, both returning 0. The test's author
 * saw odd results for a time before 1601 and left it out, so a value with the top bit set stops the run
 * by name, as a NULL or unmapped date does. The PSPSDK header (psprtc.h) differs: it declares the second
 * argument as a pointer. The recorded test declares and passes the value itself, a u64 in $a2/$a3, and
 * its two dates come out only that way, so the value is what is read. */
static uint32_t h_RtcSetWin32FileTime(CpuState *s) {
    const uint64_t filetime = (uint64_t)A2 | ((uint64_t)A3 << 32);
    if (filetime > (uint64_t)INT64_MAX)
        return hle_unmodelled_stop("sceRtcSetWin32FileTime", "with a time before 1601 is not measured");
    if (!A0 || !sr_guest_span_writable(A0, 16u))
        return hle_unmodelled_stop("sceRtcSetWin32FileTime", "with an unwritable date 0x%08x is not measured", A0);
    RtcDateTime value;
    rtc_tick_to_datetime(filetime / 10u + RTC_FILETIME_EPOCH_TICK, &value);
    return rtc_write_datetime(A0, &value) ? 0u : RTC_ILLEGAL_ADDR;
}
/* sceRtcCompareTick(const u64 *a, const u64 *b): 1, 0 or -1 for a above, equal to or below b (PSPAutotests
 * tests/rtc/arithmetic.expected, rev 49ed32cd, recorded on a PSP). That two ticks with the top bit set
 * compare unsigned follows from the tick being a u64 (psprtc.h); no row has one. A NULL or unmapped
 * pointer is not measured and stops the run by name. */
static uint32_t h_RtcCompareTick(CpuState *s) {
    uint64_t a, b;
    if (!rtc_read_u64(A0, &a) || !rtc_read_u64(A1, &b))
        return hle_unmodelled_stop("sceRtcCompareTick", "with ticks at 0x%08x and 0x%08x is not measured", A0, A1);
    return a > b ? 1u : a < b ? 0xffffffffu : 0u;
}
/* sceRtcIsLeapYear(int year): 1 or 0, and sceRtcGetDaysInMonth(int year, int month), as psprtc.h documents
 * them. PSPAutotests tests/rtc/lookup.expected (rev 49ed32cd, recorded on a PSP) has twelve years, no
 * century among them, and April 2010; PSP-SAFE-SCALAR-001 measured that 1900 has no February 29. A year
 * outside 1..9999 or a month outside 1..12 is not measured and stops the run by name. */
static uint32_t h_RtcIsLeapYear(CpuState *s) {
    if (A0 < 1u || A0 > 9999u)
        return hle_unmodelled_stop("sceRtcIsLeapYear", "with year %u is not measured", A0);
    return (uint32_t)rtc_is_leap(A0);
}
static uint32_t h_RtcGetDaysInMonth(CpuState *s) {
    if (A0 < 1u || A0 > 9999u || A1 < 1u || A1 > 12u)
        return hle_unmodelled_stop("sceRtcGetDaysInMonth", "with year %u, month %u is not measured", A0, A1);
    return rtc_days_in_month(A0, A1);
}
/* sceRtcTickAddMonths(u64 *dest, const u64 *src, int months): the source tick moved by whole calendar
 * months. PSPAutotests tests/rtc/arithmetic.expected (rev 49ed32cd, recorded on a PSP,
 * checkRtcTickAddMonths): 1970-01-01 - 2000 is 1803-05-01 and + 2000 is 2136-09-01, the time of day kept;
 * a result outside years 1..9999 returns 0 and leaves dest unwritten. Every row starts on the 1st, so a
 * day the result month does not have is not measured; it stops the run by name, as a source past year
 * 9999 and a NULL or unmapped pointer do. */
static uint32_t h_RtcTickAddMonths(CpuState *s) {
    uint64_t tick;
    if (!rtc_read_u64(A1, &tick) || !A0 || !sr_guest_span_writable(A0, 8u))
        return hle_unmodelled_stop("sceRtcTickAddMonths", "with destination 0x%08x and source 0x%08x is not "
                                   "measured", A0, A1);
    RtcDateTime value;
    rtc_tick_to_datetime(tick, &value);
    if (value.year > 9999u)
        return hle_unmodelled_stop("sceRtcTickAddMonths", "from a tick past year 9999 is not measured");
    const int64_t month = (int64_t)value.year * 12 + (int64_t)value.month - 1 + (int32_t)A2;
    if (month < 12 || month >= 10000 * 12) return 0u;
    value.year = (uint32_t)(month / 12);
    value.month = (uint32_t)(month % 12) + 1u;
    if (value.day > rtc_days_in_month(value.year, value.month))
        return hle_unmodelled_stop("sceRtcTickAddMonths", "to %u-%u, which has no day %u, is not measured",
                                   value.year, value.month, value.day);
    return rtc_write_u64(A0, rtc_datetime_to_tick(&value)) ? 0u : RTC_ILLEGAL_ADDR;
}
/* sceRtcTickAddYears(u64 *dest, const u64 *src, int years): the source tick moved by whole
 * calendar years, its month, day and time of day kept. Measured on a PSP by pspautotests
 * tests/rtc/arithmetic.expected (rev 2ed7c9c5, checkRtcTickAddYears), which fills dest with
 * 0x1337 before each call:
 *   - 2012-02-29 + 1 year is 2013-02-28 (the leap day clamps), + 4 years is 2016-02-29;
 *   - 1970-01-01 00:00:00.000445 - 1969 is 0001-01-01 (the microseconds kept), - 1968 is
 *     0002-01-01, + 2000 is 3970-01-01, - 20 is 1950-01-01; 1850 to 2300 + 1 move one year;
 *   - a result year below 1 (1970 - 1970 and beyond, 10 - 10) or above 9999 (9998 + 2) still
 *     returns 0 but leaves dest holding 0x1337, unwritten.
 * PSP-measured 2026-11-17 (PSP-3000, PSP-SAFE-SCALAR-001; docs/HARDWARE_ORACLE.md), dest preset to
 * a sentinel, two source ticks past year 9999, which follow the same rule. From 10000-01-01
 * 00:00:00, + 0 and + 1 return 0 and leave dest unwritten (rtc-addyears-y10000-plus-0,
 * rtc-addyears-y10000-plus-1) and - 1 writes the tick of 9999-01-01 (rtc-addyears-y10000-minus-1);
 * from 10001-01-01 00:00:00, - 2 writes that tick too (rtc-addyears-y10001-minus-2). A source
 * tick between those two, the rest of year 10000, takes the rule as well: that is this runtime's
 * rule, not a measurement, for ticks that lie between two measured sources which follow it.
 * A source tick past 10001-01-01 00:00:00 (RTC_ADD_YEARS_LAST_MEASURED_SOURCE), the last source
 * measured, and a NULL or unmapped pointer are not measured, so each stops the run by name. */
#define RTC_ADD_YEARS_LAST_MEASURED_SOURCE 315569520000000000ull   /* 10001-01-01 00:00:00.000000 */
static uint32_t h_RtcTickAddYears(CpuState *s) {
    uint64_t tick;
    if (!rtc_read_u64(A1, &tick))
        return hle_unmodelled_stop("sceRtcTickAddYears", "with an unreadable source 0x%08x is not measured", A1);
    if (!A0 || !sr_guest_span_writable(A0, 8u))
        return hle_unmodelled_stop("sceRtcTickAddYears", "with an unwritable destination 0x%08x is not measured", A0);
    if (tick > RTC_ADD_YEARS_LAST_MEASURED_SOURCE)
        return hle_unmodelled_stop("sceRtcTickAddYears", "from a tick past 10001-01-01 00:00:00 is not measured");
    RtcDateTime value;
    rtc_tick_to_datetime(tick, &value);
    int64_t year = (int64_t)value.year + (int32_t)A2;
    if (year < 1 || year > 9999) return 0;
    value.year = (uint32_t)year;
    if (value.month == 2u && value.day == 29u && !rtc_is_leap(value.year)) value.day = 28u;
    return rtc_write_u64(A0, rtc_datetime_to_tick(&value)) ? 0u : RTC_ILLEGAL_ADDR;
}
/* sceRtcTickAddMicroseconds / Seconds / Minutes / Hours / Days / Weeks: the source tick plus a
 * whole number of units, written to dest. PSPAutotests tests/rtc/arithmetic.expected (rev
 * f573fe8c, recorded on a PSP, checkRtcTickAddMicroseconds, -Seconds, -Minutes, -Hours, -Days and
 * -Weeks) shows plain modulo-2^64 arithmetic with a result of 0 on every row: 0001-01-01 00:00:10
 * - 11 seconds wraps to year 60267, 9999-12-31 23:59:50 + 10 seconds reaches year 10000 and the
 * huge counts wrap (e.g. + 62135596800000445 seconds reaches year 26003). The count is a 64-bit
 * value in $a2/$a3 for microseconds, seconds and minutes and a sign-extended int in $a2 for
 * hours, days and weeks (those rows pass a 64-bit constant truncated to int: + 62135596800000445
 * hours lands in year 383). A NULL or unmapped pointer is not measured, so it stops the run by
 * name, as sceRtcTickAddYears does. */
static uint32_t rtc_tick_add(const char *name, uint32_t dest, uint32_t src, uint64_t delta) {
    uint64_t tick;
    if (!rtc_read_u64(src, &tick))
        return hle_unmodelled_stop(name, "with an unreadable source 0x%08x is not measured", src);
    if (!dest || !sr_guest_span_writable(dest, 8u))
        return hle_unmodelled_stop(name, "with an unwritable destination 0x%08x is not measured", dest);
    return rtc_write_u64(dest, tick + delta) ? 0u : RTC_ILLEGAL_ADDR;
}
/* sceRtcTickAddTicks(u64 *dest, const u64 *src, u64 ticks): the PSP adds the 64-bit count in $a2/$a3 as
 * it stands. PSPAutotests tests/rtc/arithmetic.expected (rev 49ed32cd, recorded on a PSP,
 * checkRtcTickAddTicks): 62135596800000445 with -62135596800000445, +62135596800000445 and
 * +621355968000 returns 0 and gives 0, 124271193600000890 and 62136218155968445. */
static uint32_t h_RtcTickAddTicks(CpuState *s) {
    (void)s;
    return rtc_tick_add("sceRtcTickAddTicks", A0, A1, (uint64_t)A2 | ((uint64_t)A3 << 32));
}
static uint32_t h_RtcTickAddMicroseconds(CpuState *s) {
    (void)s;
    return rtc_tick_add("sceRtcTickAddMicroseconds", A0, A1, (uint64_t)A2 | ((uint64_t)A3 << 32));
}
static uint32_t h_RtcTickAddSeconds(CpuState *s) {
    (void)s;
    return rtc_tick_add("sceRtcTickAddSeconds", A0, A1, ((uint64_t)A2 | ((uint64_t)A3 << 32)) * 1000000u);
}
static uint32_t h_RtcTickAddDays(CpuState *s) {
    (void)s;
    return rtc_tick_add("sceRtcTickAddDays", A0, A1, (uint64_t)(int64_t)(int32_t)A2 * 86400000000ull);
}
static uint32_t h_RtcTickAddMinutes(CpuState *s) {
    (void)s;
    return rtc_tick_add("sceRtcTickAddMinutes", A0, A1, ((uint64_t)A2 | ((uint64_t)A3 << 32)) * 60000000u);
}
static uint32_t h_RtcTickAddHours(CpuState *s) {
    (void)s;
    return rtc_tick_add("sceRtcTickAddHours", A0, A1, (uint64_t)(int64_t)(int32_t)A2 * 3600000000ull);
}
static uint32_t h_RtcTickAddWeeks(CpuState *s) {
    (void)s;
    return rtc_tick_add("sceRtcTickAddWeeks", A0, A1, (uint64_t)(int64_t)(int32_t)A2 * 604800000000ull);
}

/* sceRtcCheckValid(const pspTime *): 0 for a valid date, else the first failing field as a negative
 * code. PSPAutotests tests/rtc/lookup.expected (f573fe8c, recorded on a PSP): 2012-09-20 07:00:00 is
 * 0; a year 10000 or a field read as a huge unsigned value (the test stores -98 and the like in the
 * 16-bit fields) fails with year -1, month -2, day -3, hour -4, minute -5, second -6 and
 * microsecond -7, in that order, the first failing field deciding ("Very invalid Date" is -1).
 * PSP-measured 2026-11-17 (PSP-3000, PSP-SAFE-SCALAR-001; docs/HARDWARE_ORACLE.md): a day of 0
 * (rtc-valid-day-0) and a day past the month's length (rtc-valid-feb-29-2023,
 * rtc-valid-feb-29-1900, rtc-valid-feb-30-2024, rtc-valid-feb-31-2024, rtc-valid-apr-31-2024) are
 * -3 as well, and a day of 0 with an hour of 24 is still -3 (rtc-valid-day-0-hour-24). The cells
 * are January, February in a leap, a plain and a century year, and April; the other months take
 * the same rule from the month table valid dates already use.
 * A NULL or unmapped pointer is not measured and stops the run by name. */
static uint32_t h_RtcCheckValid(CpuState *s) {
    (void)s;
    if (!A0 || !sr_guest_span_readable(A0, 16u))
        return hle_unmodelled_stop("sceRtcCheckValid", "with an unreadable date 0x%08x is not measured", A0);
    uint32_t year = MEM_R16(A0 + 0u), month = MEM_R16(A0 + 2u), day = MEM_R16(A0 + 4u);
    if (year < 1u || year > 9999u) return (uint32_t)-1;
    if (month < 1u || month > 12u) return (uint32_t)-2;
    if (day < 1u || day > rtc_days_in_month(year, month)) return (uint32_t)-3;
    if (MEM_R16(A0 + 6u) > 23u) return (uint32_t)-4;
    if (MEM_R16(A0 + 8u) > 59u) return (uint32_t)-5;
    if (MEM_R16(A0 + 10u) > 59u) return (uint32_t)-6;
    if (MEM_R32(A0 + 12u) > 999999u) return (uint32_t)-7;
    return 0;
}

/* sceRtcGetDayOfWeek(year, month, day): 0 is Sunday. Measured on a PSP by PSPAutotests
 * tests/rtc/lookup.expected (f573fe8c, checkDayOfWeek): 2010-04-27 is 2, and a day outside the
 * month carries linearly (2000-01-00 is 5, 2000-01-2458 is 6, 2001-01-00 is 0, 2001-01-2458 is 1).
 * A month of 0 or above 12, a year outside 1..9999 and a day above 1000000 are measured only at
 * exact triples, answered from the table: seven from lookup.expected, and eight PSP-measured
 * 2026-11-17 (PSP-3000, PSP-SAFE-SCALAR-001; docs/HARDWARE_ORACLE.md): rtc-dow-month-0,
 * rtc-dow-month-13 (the same answer on a second call, rtc-dow-month-13-again), rtc-dow-month-14,
 * rtc-dow-month-24, rtc-dow-year-0, rtc-dow-year-10000, rtc-dow-day-1000001 and rtc-dow-day-max.
 * The triples do not fit one calendar rule (month 13 answers as the next January, month 0 not as
 * the last December; day 1000001 carries linearly, day 0x7fffffff does not), so no rule is drawn
 * from them: any other such month, year or day is not measured and stops the run by name. */
static uint32_t h_RtcGetDayOfWeek(CpuState *s) {
    (void)s;
    uint32_t year = A0, month = A1, day = A2;
    const int month_out = month < 1u || month > 12u;
    if (month_out || year < 1u || year > 9999u || day > 1000000u) {
        static const struct { uint32_t y, m, d, dow; } measured[] = {
            { 166970016u, 1024u, 0u, 3u },
            { 2000u, 0u, 0u, 1u }, { 2000u, 573u, 0u, 0u }, { 2000u, 4587u, 2458u, 0u },
            { 2001u, 0u, 0u, 2u }, { 2001u, 573u, 0u, 1u }, { 2001u, 4587u, 2458u, 1u },
            /* PSP-SAFE-SCALAR-001 */
            { 2026u, 0u, 1u, 6u }, { 2026u, 13u, 1u, 5u }, { 2026u, 14u, 15u, 1u }, { 2026u, 24u, 1u, 6u },
            { 0u, 1u, 1u, 0u }, { 10000u, 1u, 1u, 6u },
            { 2026u, 1u, 1000001u, 5u }, { 2026u, 1u, 0x7fffffffu, 0u },
        };
        for (size_t i = 0; i < sizeof measured / sizeof measured[0]; i++)
            if (measured[i].y == year && measured[i].m == month && measured[i].d == day) return measured[i].dow;
        if (month_out)
            return hle_unmodelled_stop("sceRtcGetDayOfWeek", "with month %u (year %u, day %u) is not measured", month, year, day);
        return hle_unmodelled_stop("sceRtcGetDayOfWeek", "with year %u, day %u is not measured", year, day);
    }
    /* 0001-01-01 is a Monday in the proleptic Gregorian calendar. */
    RtcDateTime value = { year, month, 1u, 0u, 0u, 0u, 0u };
    int64_t days = (int64_t)(rtc_datetime_to_tick(&value) / 86400000000ull) + (int64_t)day - 1;
    return (uint32_t)((days + 1) % 7);
}
/* sceRtcGetTickResolution(void): ticks per second. The RTC tick is one microsecond, the unit every
 * tick conversion above uses (pspautotests rtc tests); uOFW src/kd/rtc/rtc.c (MIT) reconstructs
 * this function, marked as matching the firmware's assembly, as returning 1000000. */
static uint32_t h_RtcGetTickResolution(CpuState *s) { (void)s; return 1000000u; }
/* Fill a pspTime {u16 year,month,day,hour,min,sec; u32 usec}. The explicit
 * current-clock variant accepts a signed PSP timezone offset in minutes. */
static uint32_t h_RtcGetCurrentClock(CpuState *s) {
    (void)s;
    if (!sr_guest_span_writable(A0, 16u)) return RTC_ILLEGAL_ADDR;
    uint64_t local_tick;
    rtc_add_offset_wrap(rtc_now_tick(), (int32_t)A1, &local_tick);
    RtcDateTime value;
    rtc_tick_to_datetime(local_tick, &value);
    return rtc_write_datetime(A0, &value) ? 0u : RTC_ILLEGAL_ADDR;
}
static uint32_t h_RtcGetCurrentClockLocal(CpuState *s) {
    (void)s;
    if (!sr_guest_span_writable(A0, 16u)) return RTC_ILLEGAL_ADDR;
    uint64_t local_tick;
    rtc_add_offset_wrap(rtc_now_tick(), psp_profile_local_offset_minutes(NULL, NULL), &local_tick);
    RtcDateTime value;
    rtc_tick_to_datetime(local_tick, &value);
    return rtc_write_datetime(A0, &value) ? 0u : RTC_ILLEGAL_ADDR;
}
/* sceRtcFormatRFC2822 / RFC3339(char *out, const u64 *tick, int minutes) and their LocalTime forms, which
 * take the offset from the PSP profile as the other local RTC calls do. PSPAutotests
 * tests/rtc/convert.expected (rev 49ed32cd, recorded on a PSP, checkRFC2822 and checkRFC3339) has two dates
 * at offset 0: "Mon, 30 Jan 2012 02:12:15 +0000" and "2012-01-30T02:12:15.00Z". Another offset, the
 * fixed ".00" for a larger fraction and the invalid-address result are PPSSPP-derived, not PSP-measured
 * (hrydgard/ppsspp 7fab97c05f9568b17ac79c235b945f568eaf6384, Core/HLE/sceRtc.cpp, __RtcFormatRFC2822 and
 * __RtcFormatRFC3339). */
static uint32_t rtc_format(uint32_t out, uint32_t src, int64_t offset, int rfc3339) {
    static const char *const days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static int noted;
    uint64_t tick, local;
    const int valid = out && sr_guest_span_writable(out, 32u) && !(src & 3u) && rtc_read_u64(src, &tick);
    if (!noted && (!valid || offset != 0 || (rfc3339 && tick % 1000000u >= 10000u))) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceRtcFormatRFC2822 and sceRtcFormatRFC3339 "
                        "with a time offset, a fraction from 0.01 s up or an invalid pointer\n");
    }
    if (!valid) return 0xffffffffu;
    rtc_add_offset_wrap(tick, offset, &local);
    RtcDateTime date;
    rtc_tick_to_datetime(local, &date);
    const uint64_t magnitude = offset < 0 ? (uint64_t)(-offset) : (uint64_t)offset;
    const unsigned long long zone_hours = magnitude / 60u, zone_minutes = magnitude % 60u;
    const char sign = offset < 0 ? '-' : '+';
    char result[128];
    if (!rfc3339) {
        snprintf(result, sizeof(result), "%s, %02u %s %04u %02u:%02u:%02u %c%02llu%02llu",
                 days[(local / 86400000000ull + 1u) % 7u], date.day, months[date.month - 1u], date.year,
                 date.hour, date.minute, date.second, sign, zone_hours, zone_minutes);
    } else {
        const int n = snprintf(result, sizeof(result), "%04u-%02u-%02uT%02u:%02u:%02u.00", date.year, date.month,
                               date.day, date.hour, date.minute, date.second);
        if (offset == 0) snprintf(result + n, sizeof(result) - (size_t)n, "Z");
        else snprintf(result + n, sizeof(result) - (size_t)n, "%c%02llu:%02llu", sign, zone_hours, zone_minutes);
    }
    result[31] = 0;
    for (size_t i = 0; i < 32u; i++) { MEM_W8(out + (uint32_t)i, result[i]); if (!result[i]) break; }
    return 0;
}
static uint32_t h_RtcFormatRFC2822(CpuState *s) { (void)s; return rtc_format(A0, A1, (int32_t)A2, 0); }
static uint32_t h_RtcFormatRFC3339(CpuState *s) { (void)s; return rtc_format(A0, A1, (int32_t)A2, 1); }
static uint32_t h_RtcFormatRFC2822Local(CpuState *s) {
    (void)s;
    return rtc_format(A0, A1, psp_profile_local_offset_minutes(NULL, NULL), 0);
}
static uint32_t h_RtcFormatRFC3339Local(CpuState *s) {
    (void)s;
    return rtc_format(A0, A1, psp_profile_local_offset_minutes(NULL, NULL), 1);
}

/* `count` decimal digits at *p; *p moves past them. */
static int rtc_parse_digits(const char **p, int count, uint32_t *out) {
    uint32_t value = 0u;
    for (int i = 0; i < count; i++, (*p)++) {
        if (**p < '0' || **p > '9') return 0;
        value = value * 10u + (uint32_t)(**p - '0');
    }
    *out = value;
    return 1;
}
static int rtc_parse_char(const char **p, char c) { return **p == c && *(*p)++ != '\0'; }
/* "07:12:15" */
static int rtc_parse_clock(const char **p, RtcDateTime *date) {
    return rtc_parse_digits(p, 2, &date->hour) && rtc_parse_char(p, ':') &&
           rtc_parse_digits(p, 2, &date->minute) && rtc_parse_char(p, ':') &&
           rtc_parse_digits(p, 2, &date->second);
}
/* "+01:00" (colon) or "+0100", to the end of the text. */
static int rtc_parse_zone(const char *p, int colon, int *minutes, int strict) {
    uint32_t hours, rest;
    const int west = *p == '-';
    if (*p != '+' && *p != '-') return 0;
    p++;
    if (!rtc_parse_digits(&p, 2, &hours) || (colon && !rtc_parse_char(&p, ':')) ||
        !rtc_parse_digits(&p, 2, &rest) || *p) return 0;
    if (strict && (hours > 23 || rest > 59)) return 0;
    *minutes = (west ? -1 : 1) * (int)(hours * 60u + rest);
    return 1;
}
/* RFC 3339, "2010-09-20T07:12:15.00+01:00": the fraction may be missing, the zone may be Z. */
static int rtc_parse_rfc3339(const char *p, RtcDateTime *date, int *minutes, int *derived, int strict) {
    if (!rtc_parse_digits(&p, 4, &date->year) || !rtc_parse_char(&p, '-') ||
        !rtc_parse_digits(&p, 2, &date->month) || !rtc_parse_char(&p, '-') ||
        !rtc_parse_digits(&p, 2, &date->day) || (!rtc_parse_char(&p, 'T') && !(strict && rtc_parse_char(&p, 't'))) ||
        !rtc_parse_clock(&p, date))
        return 0;
    if (rtc_parse_char(&p, '.')) {
        uint32_t digits = 0u;
        for (uint32_t unit = 100000u; unit && *p >= '0' && *p <= '9'; unit /= 10u, p++, digits++)
            date->microsecond += unit * (uint32_t)(*p - '0');
        if (strict && !digits) return 0;
        if (digits != 2u || date->microsecond) *derived = 1;
    }
    if ((*p == 'Z' || (strict && *p == 'z')) && !p[1]) return 1;
    return rtc_parse_zone(p, 1, minutes, strict);
}
/* PSPSDK psprtc.h and RFC 3339 section 5.6. ParseDateTime's recorded errors and
 * permissive zones do not establish how this separate entry handles bad text. A fraction other than .00 is
 * unmeasured in both, and named once in the log. */
static uint32_t h_RtcParseRFC3339(CpuState *s) {
    static int noted;
    char text[64];
    RtcDateTime date = {0};
    int minutes = 0, derived = 0;
    if (!A0 || !A1 || ((A0 | A1) & 0x80000000u) || !sr_guest_span_writable(A0, 8u) ||
        !guest_cstr(A1, text, sizeof text))
        return hle_unmodelled_stop("sceRtcParseRFC3339", "cannot read the text or write the tick");
    if (!rtc_parse_rfc3339(text, &date, &minutes, &derived, 1) || !date.year || !date.day ||
        date.day > rtc_days_in_month(date.year, date.month) || date.hour > 23 ||
        date.minute > 59 || date.second > 59)
        return hle_unmodelled_stop("sceRtcParseRFC3339", "cannot parse this date");
    const uint64_t local = rtc_datetime_to_tick(&date);
    if (minutes > 0 && local < (uint64_t)minutes * 60000000u)
        return hle_unmodelled_stop("sceRtcParseRFC3339", "the time falls before year 1");
    if (derived && !noted) {
        noted = 1;
        fprintf(stderr, "HLE: not PSP-measured: sceRtcParseRFC3339 with a fraction other than .00, read as RFC 3339 "
                        "has it\n");
    }
    uint64_t utc;
    rtc_add_offset_wrap(local, -(int64_t)minutes, &utc);
    return rtc_write_u64(A0, utc) ? 0u : RTC_ILLEGAL_ADDR;
}

/* RFC 2822, "Mon, 30 Jan 2012 02:12:15 +0000": a weekday and single spaces are needed. */
static int rtc_parse_rfc2822(const char *p, RtcDateTime *date, int *minutes, int *derived) {
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    static const char *const weekdays[] = {"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
    const size_t word = strcspn(p, " ,");
    int known = 0;
    for (size_t i = 0; i < 7u; i++)
        if ((word == 3u || word == strlen(weekdays[i])) && !strncmp(p, weekdays[i], word)) known = 1;
    if (!known) *derived = 1;
    p += word;
    if (!rtc_parse_char(&p, ',') || !rtc_parse_char(&p, ' ') || !rtc_parse_digits(&p, 2, &date->day) ||
        !rtc_parse_char(&p, ' ')) return 0;
    for (uint32_t i = 0; i < 12u; i++)
        if (!strncmp(p, months + 3u * i, 3u)) date->month = i + 1u;
    if (!date->month) return 0;
    p += 3;
    if (!rtc_parse_char(&p, ' ') || !rtc_parse_digits(&p, 4, &date->year) || !rtc_parse_char(&p, ' ') ||
        !rtc_parse_clock(&p, date) || !rtc_parse_char(&p, ' ') || !rtc_parse_zone(p, 0, minutes, 0)) return 0;
    if (*minutes) *derived = 1;
    return 1;
}
/* sceRtcParseDateTime(u64 *tick, const char *text): the UTC tick of an RFC 3339 or RFC 2822 date.
 * PSPAutotests tests/rtc/convert.expected (rev 49ed32cd, recorded on a PSP, fourteen texts): five are read
 * (RFC 3339 with Z, with +01:00 and without a fraction; RFC 2822 with a short and a full weekday) and
 * return 0; the others (no zone, a space for the T, a time or a date alone, no weekday, two spaces, words,
 * an empty text) return -1 and leave the tick as it was. PPSSPP-derived, not PSP-measured
 * (hrydgard/ppsspp 6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655, Core/HLE/sceRtc.cpp, rtcParseRFC3339 and
 * rtcParseRFC2822), said once in the log: a fraction other than .00, an RFC 2822 zone other than +0000
 * and a first word that is no weekday. A zone's digits are taken as they stand, +99:99 as well: INFERRED, the
 * recording has +01:00 alone and PPSSPP has no limit either. A date that doesn't exist, one that the zone moves before year 1
 * and a NULL (it crashes a PSP) or unmapped pointer stop the run by name. */
static uint32_t h_RtcParseDateTime(CpuState *s) {
    static int noted;
    char text[64];
    RtcDateTime date = {0};
    int minutes = 0, derived = 0;
    if (!A0 || !sr_guest_span_writable(A0, 8u) || !A1 || !sr_guest_span_readable(A1, 1u))
        return hle_unmodelled_stop("sceRtcParseDateTime", "with tick 0x%08x and text 0x%08x is not measured", A0, A1);
    if (!guest_cstr(A1, text, sizeof text)) return 0xffffffffu;   /* longer than either form */
    if (!rtc_parse_rfc3339(text, &date, &minutes, &derived, 0)) {
        memset(&date, 0, sizeof date);
        minutes = derived = 0;
        if (!rtc_parse_rfc2822(text, &date, &minutes, &derived)) return 0xffffffffu;
    }
    if (!date.year || !date.day || date.day > rtc_days_in_month(date.year, date.month) || date.hour > 23u ||
        date.minute > 59u || date.second > 59u)
        return hle_unmodelled_stop("sceRtcParseDateTime", "with a date that doesn't exist (%u-%u-%u %u:%u:%u) is "
                                   "not measured", date.year, date.month, date.day, date.hour, date.minute, date.second);
    const uint64_t local = rtc_datetime_to_tick(&date);
    if (minutes > 0 && local < (uint64_t)minutes * 60000000u)
        return hle_unmodelled_stop("sceRtcParseDateTime", "with a time before year 1 is not measured");
    if (derived && !noted) {
        noted = 1;
        fprintf(stderr, "HLE: PPSSPP-derived, not PSP-measured: sceRtcParseDateTime with a fraction, an RFC 2822 "
                        "time zone or a first word that is no weekday\n");
    }
    uint64_t utc;
    rtc_add_offset_wrap(local, -(int64_t)minutes, &utc);
    return rtc_write_u64(A0, utc) ? 0u : RTC_ILLEGAL_ADDR;
}

static uint32_t h_RtcConvertUtcToLocal(CpuState *s) {
    (void)s;
    uint64_t in, out;
    if (!A0 || !A1 || !rtc_read_u64(A0, &in) || !sr_guest_span_writable(A1, 8u) ||
        !rtc_add_offset(in, psp_profile_local_offset_minutes(NULL, NULL), &out)) return RTC_ILLEGAL_ADDR;
    return rtc_write_u64(A1, out) ? 0u : RTC_ILLEGAL_ADDR;
}
static uint32_t h_RtcConvertLocalToUtc(CpuState *s) {
    (void)s;
    uint64_t in, out;
    if (!A0 || !A1 || !rtc_read_u64(A0, &in) || !sr_guest_span_writable(A1, 8u) ||
        !rtc_add_offset(in, -psp_profile_local_offset_minutes(NULL, NULL), &out)) return RTC_ILLEGAL_ADDR;
    return rtc_write_u64(A1, out) ? 0u : RTC_ILLEGAL_ADDR;
}

/* #5334, hle-rtc-callback, boot 456. The menu already held the slot. Keeping the
 * registration on the callback releases it on deletion, owner exit and LoadExec. */
static CallbackEntry *rtc_callback(void) {
    for (size_t i = 0; i < s_callbacks_len; i++)
        if (s_callbacks[i].rtc_registered) return &s_callbacks[i];
    return NULL;
}

static uint32_t h_RtcRegisterCallback(CpuState *s) {
    const int index = sr_callback_find_in_table(A0);
    if (index < 0) return 0x80000100u;
    if (rtc_callback()) return 0x80000020u;
    static int noted;
    if (!noted) {
        noted = 1;
        fprintf(stderr, "HLE: sceRtcRegisterCallback and sceRtcUnregisterCallback infer one free slot "
                        "in a game, released on removal or callback deletion (#5334)\n");
    }
    s_callbacks[index].rtc_registered = 1;
    return 0u;
}

static uint32_t h_RtcUnregisterCallback(CpuState *s) {
    CallbackEntry *cb = rtc_callback();
    if (!cb || cb->uid != A0) return 0x80000025u;
    cb->rtc_registered = 0;
    return 0u;
}

/* Only the no-alarm state has been recorded. */
static const uint64_t rtc_alarm_tick = 0u;

static uint32_t h_RtcIsAlarmed(CpuState *s) {
    (void)s;
    return rtc_alarm_tick != 0u;
}

static uint32_t h_RtcGetAlarmTick(CpuState *s) {
    if (rtc_write_u64(A0, rtc_alarm_tick)) return 0u;
    fprintf(stderr, "HLE: sceRtcGetAlarmTick infers ILLEGAL_ADDR for an unwritable tick\n");
    return RTC_ILLEGAL_ADDR;
}

static uint32_t h_RtcSetAlarmTick(CpuState *s) {
    (void)s;
    return hle_unmodelled_stop("sceRtcSetAlarmTick", "alarm delivery is not measured (#5334)");
}

/* Registration runs of the shared helpers in hle.c (#307). Each holds one run of this file's
 * registrations, in their order, and is called from the helper where the run stood. */

/* From hle_register_launch_sweep_blocker_handlers(). */
void hle_register_launch_sweep_blocker_rtc(void) {
    sr_hle_register(0x27c4594c, "sceRtcGetTime_t", h_RtcGetTime_t);
    sr_hle_register(0x42842c77, "sceRtcTickAddYears", h_RtcTickAddYears);
    sr_hle_register(0xc41c2853, "sceRtcGetTickResolution", h_RtcGetTickResolution);
}

/* From hle_register_time_handlers(). */
void hle_register_time_rtc(void) {
    sr_hle_register(0xfb3b18cdu, "sceRtcRegisterCallback", h_RtcRegisterCallback);
    sr_hle_register(0x6a676d2du, "sceRtcUnregisterCallback", h_RtcUnregisterCallback);
    sr_hle_register(0x81fcda34u, "sceRtcIsAlarmed", h_RtcIsAlarmed);
    sr_hle_register(0xc2ddbeb5u, "sceRtcGetAlarmTick", h_RtcGetAlarmTick);
    sr_hle_register(0x7d1fbed3u, "sceRtcSetAlarmTick", h_RtcSetAlarmTick);
    sr_hle_register(0x6ff40acc, "sceRtcGetTick", h_RtcGetTick);
    sr_hle_register(0x7ed29e40, "sceRtcSetTick", h_RtcSetTick);
    sr_hle_register(0xcf561893, "sceRtcGetWin32FileTime", h_RtcGetWin32FileTime);
    sr_hle_register(0xe1c93e47, "sceRtcGetTime64_t", h_RtcGetTime64_t);
    sr_hle_register(0x4cfa57b0, "sceRtcGetCurrentClock", h_RtcGetCurrentClock);
    sr_hle_register(0xe7c27d1b, "sceRtcGetCurrentClockLocalTime", h_RtcGetCurrentClockLocal);
    sr_hle_register(0x3f7ad767, "sceRtcGetCurrentTick", h_RtcGetCurrentTick);
    sr_hle_register(0x34885e0d, "sceRtcConvertUtcToLocalTime", h_RtcConvertUtcToLocal);
    sr_hle_register(0x779242a2, "sceRtcConvertLocalTimeToUTC", h_RtcConvertLocalToUtc);
    sr_hle_register(0x7de6711b, "sceRtcFormatRFC2822LocalTime", h_RtcFormatRFC2822Local);
    sr_hle_register(0x27f98543u, "sceRtcFormatRFC3339LocalTime", h_RtcFormatRFC3339Local);
    sr_hle_register(0xc663b3b9u, "sceRtcFormatRFC2822", h_RtcFormatRFC2822);
    sr_hle_register(0x0498fb3cu, "sceRtcFormatRFC3339", h_RtcFormatRFC3339);
    sr_hle_register(0x28e1e988u, "sceRtcParseRFC3339", h_RtcParseRFC3339);
    sr_hle_register(0xdfbc5f16u, "sceRtcParseDateTime", h_RtcParseDateTime);
}

/* From hle_register_unregistered_import_batch(). */
void hle_register_unregistered_import_rtc(void) {
    sr_hle_register(0x3a807cc8u, "sceRtcSetTime_t", h_RtcSetTime_t);
    sr_hle_register(0x1909c99bu, "sceRtcSetTime64_t", h_RtcSetTime64_t);
    sr_hle_register(0xf006f264u, "sceRtcSetDosTime", h_RtcSetDosTime);
    sr_hle_register(0x36075567u, "sceRtcGetDosTime", h_RtcGetDosTime);
    sr_hle_register(0x7ace4c04u, "sceRtcSetWin32FileTime", h_RtcSetWin32FileTime);
    sr_hle_register(0x9ed0ae87u, "sceRtcCompareTick", h_RtcCompareTick);
    sr_hle_register(0x42307a17u, "sceRtcIsLeapYear", h_RtcIsLeapYear);
    sr_hle_register(0x05ef322cu, "sceRtcGetDaysInMonth", h_RtcGetDaysInMonth);
    sr_hle_register(0xdbf74f1bu, "sceRtcTickAddMonths", h_RtcTickAddMonths);
    sr_hle_register(0x44f45e05, "sceRtcTickAddTicks", h_RtcTickAddTicks);
    sr_hle_register(0xf2a4afe5, "sceRtcTickAddSeconds", h_RtcTickAddSeconds);
    sr_hle_register(0x26d25a5d, "sceRtcTickAddMicroseconds", h_RtcTickAddMicroseconds);
    sr_hle_register(0xe51b4b7a, "sceRtcTickAddDays", h_RtcTickAddDays);
    sr_hle_register(0xe6605bca, "sceRtcTickAddMinutes", h_RtcTickAddMinutes);
    sr_hle_register(0x26d7a24a, "sceRtcTickAddHours", h_RtcTickAddHours);
    sr_hle_register(0xcf3a2ca8, "sceRtcTickAddWeeks", h_RtcTickAddWeeks);
    sr_hle_register(0x57726bc1, "sceRtcGetDayOfWeek", h_RtcGetDayOfWeek);
    sr_hle_register(0x4b1b5e82, "sceRtcCheckValid", h_RtcCheckValid);
    sr_hle_register(0x011f03c1u, "sceRtcGetAccumulativeTime", h_RtcGetAccumulativeTime);
    sr_hle_register(0x029ca3b3u, "sceRtcGetAccumlativeTime", h_RtcGetAccumulativeTime);
}
