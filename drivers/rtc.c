package drivers;
import arch;
import types;

typedef types.uint8_t  u8;
typedef types.uint16_t u16;
typedef types.uint32_t u32;
typedef types.uint64_t u64;
typedef types.int64_t  i64;

extern void kprintf(const char *fmt, ...);

/* ---------------------------------------------------------------------------
 * CMOS Real-Time Clock (MC146818) wall-clock reader.
 *
 * Reads UTC date/time from I/O ports 0x70/0x71 at boot with UIP wait and
 * double-read consistency, converts BCD/12h if configured, and computes
 * Unix epoch seconds (1970-01-01T00:00:00Z). Combined with the kernel
 * monotonic clock (TSC/LAPIC) this backs CLOCK_REALTIME and gettimeofday.
 * ------------------------------------------------------------------------- */

enum {
    CMOS_ADDR = 0x70,
    CMOS_DATA = 0x71,

    RTC_REG_SEC     = 0x00,
    RTC_REG_MIN     = 0x02,
    RTC_REG_HOUR    = 0x04,
    RTC_REG_DAY     = 0x07,
    RTC_REG_MONTH   = 0x08,
    RTC_REG_YEAR    = 0x09,
    RTC_REG_STAT_A  = 0x0A,
    RTC_REG_STAT_B  = 0x0B,
    RTC_REG_CENTURY = 0x32,

    RTC_UIP_BIT     = 0x80,
    RTC_STATB_24H   = 0x02,
    RTC_STATB_BIN   = 0x04
};

static u32 rtc_ok;
static u64 rtc_epoch_base;
static u64 rtc_mono_base_ns;
static u32 rtc_year;
static u32 rtc_month;
static u32 rtc_day;
static u32 rtc_hour;
static u32 rtc_min;
static u32 rtc_sec;

static u8 cmos_read(u8 reg) {
    arch.outb(CMOS_ADDR, (u8)(reg & 0x7Fu));
    arch.io_wait();
    return arch.inb(CMOS_DATA);
}

static void rtc_wait_uip_clear(void) {
    u32 tries;
    for (tries = 0; tries < 100000u; tries++) {
        if ((cmos_read(RTC_REG_STAT_A) & RTC_UIP_BIT) == 0) {
            return;
        }
        arch.cpu_pause();
    }
}

static u8 bcd_to_bin(u8 v) {
    return (u8)(((v >> 4) * 10u) + (v & 0x0Fu));
}

/* Howard Hinnant civil-to-days algorithm (1970-01-01 = 0). */
static u64 civil_to_unix(u32 y, u32 m, u32 d, u32 hh, u32 mm, u32 ss) {
    u64 era;
    u64 yoe;
    u64 doy;
    u64 doe;
    i64 days;
    if (m <= 2u) {
        y -= 1u;
        m += 9u;
    } else {
        m -= 3u;
    }
    era = (u64)(y / 400u);
    yoe = (u64)y - era * 400ULL;
    doy = (u64)((153u * m + 2u) / 5u + d - 1u);
    doe = yoe * 365ULL + yoe / 4ULL - yoe / 100ULL + doy;
    days = (i64)(era * 146097ULL + doe) - 719468LL;
    if (days < 0) {
        days = 0;
    }
    return (u64)days * 86400ULL + (u64)hh * 3600ULL + (u64)mm * 60ULL + (u64)ss;
}

static void put2(char *dst, u32 v) {
    dst[0] = (char)('0' + ((v / 10u) % 10u));
    dst[1] = (char)('0' + (v % 10u));
}

void rtc_init(u64 boot_mono_ns) {
    u8 s0, m0, h0, d0, mo0, y0, c0, rb0;
    u8 s1, m1, h1, d1, mo1, y1, c1, rb1;
    u32 tries;
    u32 pm;
    u32 full_year;
    u32 sec, min, hour, day, month, year, cent;

    rtc_wait_uip_clear();
    s0 = cmos_read(RTC_REG_SEC);
    m0 = cmos_read(RTC_REG_MIN);
    h0 = cmos_read(RTC_REG_HOUR);
    d0 = cmos_read(RTC_REG_DAY);
    mo0 = cmos_read(RTC_REG_MONTH);
    y0 = cmos_read(RTC_REG_YEAR);
    c0 = cmos_read(RTC_REG_CENTURY);
    rb0 = cmos_read(RTC_REG_STAT_B);

    for (tries = 0; tries < 16u; tries++) {
        rtc_wait_uip_clear();
        s1 = cmos_read(RTC_REG_SEC);
        m1 = cmos_read(RTC_REG_MIN);
        h1 = cmos_read(RTC_REG_HOUR);
        d1 = cmos_read(RTC_REG_DAY);
        mo1 = cmos_read(RTC_REG_MONTH);
        y1 = cmos_read(RTC_REG_YEAR);
        c1 = cmos_read(RTC_REG_CENTURY);
        rb1 = cmos_read(RTC_REG_STAT_B);
        if (s0 == s1 && m0 == m1 && h0 == h1 && d0 == d1
            && mo0 == mo1 && y0 == y1 && c0 == c1 && rb0 == rb1) {
            break;
        }
        s0 = s1; m0 = m1; h0 = h1; d0 = d1;
        mo0 = mo1; y0 = y1; c0 = c1; rb0 = rb1;
    }

    pm = (u32)(h0 & 0x80u);
    h0 = (u8)(h0 & 0x7Fu);

    if ((rb0 & RTC_STATB_BIN) == 0) {
        sec   = bcd_to_bin(s0);
        min   = bcd_to_bin(m0);
        hour  = bcd_to_bin(h0);
        day   = bcd_to_bin(d0);
        month = bcd_to_bin(mo0);
        year  = bcd_to_bin(y0);
        cent  = bcd_to_bin(c0);
    } else {
        sec   = s0;
        min   = m0;
        hour  = h0;
        day   = d0;
        month = mo0;
        year  = y0;
        cent  = c0;
    }

    if ((rb0 & RTC_STATB_24H) == 0) {
        if (pm != 0) {
            if (hour < 12u) hour += 12u;
        } else {
            if (hour == 12u) hour = 0u;
        }
    }

    if (cent >= 19u && cent <= 21u) {
        full_year = cent * 100u + year;
    } else {
        full_year = (year >= 70u ? 1900u : 2000u) + year;
    }

    if (full_year < 1970u || month < 1u || month > 12u || day < 1u || day > 31u
        || hour >= 24u || min >= 60u || sec >= 60u) {
        rtc_ok = 0;
        rtc_epoch_base = 0;
        rtc_mono_base_ns = boot_mono_ns;
        kprintf("[RTC] CMOS time invalid (%u-%u-%u %u:%u:%u); CLOCK_REALTIME stays boot-relative\n",
                (u64)full_year, (u64)month, (u64)day,
                (u64)hour, (u64)min, (u64)sec);
        return;
    }

    rtc_year = full_year;
    rtc_month = month;
    rtc_day = day;
    rtc_hour = hour;
    rtc_min = min;
    rtc_sec = sec;
    rtc_epoch_base = civil_to_unix(full_year, month, day, hour, min, sec);
    rtc_mono_base_ns = boot_mono_ns;
    rtc_ok = 1;

    {
        char ts[24];
        ts[0] = (char)('0' + ((full_year / 1000u) % 10u));
        ts[1] = (char)('0' + ((full_year / 100u) % 10u));
        ts[2] = (char)('0' + ((full_year / 10u) % 10u));
        ts[3] = (char)('0' + (full_year % 10u));
        ts[4] = '-';
        put2(ts + 5, month);
        ts[7] = '-';
        put2(ts + 8, day);
        ts[10] = ' ';
        put2(ts + 11, hour);
        ts[13] = ':';
        put2(ts + 14, min);
        ts[16] = ':';
        put2(ts + 17, sec);
        ts[19] = 0;
        kprintf("[RTC] CMOS UTC %s (epoch=%u)\n", ts, rtc_epoch_base);
    }
}

u32 rtc_present(void) {
    return rtc_ok;
}

u64 rtc_boot_epoch(void) {
    return rtc_epoch_base;
}

u64 rtc_boot_mono_ns(void) {
    return rtc_mono_base_ns;
}

void rtc_boot_ymd_hms(u32 *y, u32 *m, u32 *d, u32 *hh, u32 *mm, u32 *ss) {
    if (y)  *y  = rtc_year;
    if (m)  *m  = rtc_month;
    if (d)  *d  = rtc_day;
    if (hh) *hh = rtc_hour;
    if (mm) *mm = rtc_min;
    if (ss) *ss = rtc_sec;
}
