#include <stdint.h>
#include <kernel/kdf.h>
#include <stddef.h>

#ifndef RTC_DEBUG_MODE
#define RTC_DEBUG_MODE 1
#endif

typedef struct {
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  min;
    uint8_t  sec;
} rtc_datetime_t;

static KernelAPI* g_kapi = 0;

static void rtc_log(const char* fmt, ...) {
#if RTC_DEBUG_MODE == 1
    if (!g_kapi || !g_kapi->printk) return;
    __builtin_va_list args;
    __builtin_va_start(args, fmt);
    /* printk varyadik imzasına doğrudan paslamak için basit sarmalayıcı */
    __builtin_va_end(args);
    (void)fmt;
#else
    (void)fmt;
#endif
}

static inline uint8_t rtc_read_reg(uint8_t reg) {
    if (!g_kapi || !g_kapi->outb || !g_kapi->inb) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[RTC-DBG] HATA: outb/inb veya g_kapi eksik (reg=0x%x)\n", (uint32_t)reg);
        }
        return 0;
    }
    g_kapi->outb(0x70, (uint8_t)(0x80 | reg));
    uint8_t val = g_kapi->inb(0x71);
#if RTC_DEBUG_MODE == 1
    if (g_kapi->printk) {
        g_kapi->printk("[RTC-DBG] reg=0x%x -> val=0x%x (%u)\n", (uint32_t)reg, (uint32_t)val, (uint32_t)val);
    }
#endif
    return val;
}

static inline int rtc_uip(void) {
    uint8_t s_a = rtc_read_reg(0x0A);
    int busy = (s_a & 0x80) ? 1 : 0;
#if RTC_DEBUG_MODE == 1
    if (g_kapi && g_kapi->printk && busy) {
        g_kapi->printk("[RTC-DBG] StatusA=0x%x -> UIP aktif (guncelleniyor)\n", (uint32_t)s_a);
    }
#endif
    return busy;
}

static inline uint8_t bcd_to_bin(uint8_t v) {
    return (uint8_t)((v & 0x0F) + ((v >> 4) * 10));
}

static int rtc_read_datetime_impl(rtc_datetime_t* out) {
    if (!out) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[RTC-DBG] HATA: rtc_read_datetime_impl out == NULL\n");
        }
        return 0;
    }

    int uip_waited = 0;
    for (int i = 0; i < 100000; i++) {
        if (!rtc_uip()) break;
        uip_waited++;
    }

    uint8_t statusB = rtc_read_reg(0x0B);
    int is_binary = (statusB & 0x04) ? 1 : 0;
    int is_24h    = (statusB & 0x02) ? 1 : 0;

#if RTC_DEBUG_MODE == 1
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[RTC-DBG] uip_waited=%d StatusB=0x%x binary=%d 24h=%d\n",
                     uip_waited, (uint32_t)statusB, is_binary, is_24h);
    }
#endif

    uint8_t sec1, min1, hour1, day1, mon1, year1;
    uint8_t sec2, min2, hour2, day2, mon2, year2;

    for (int tries = 0; tries < 10; tries++) {
        while (rtc_uip()) { }

        sec1  = rtc_read_reg(0x00);
        min1  = rtc_read_reg(0x02);
        hour1 = rtc_read_reg(0x04);
        day1  = rtc_read_reg(0x07);
        mon1  = rtc_read_reg(0x08);
        year1 = rtc_read_reg(0x09);

        while (rtc_uip()) { }

        sec2  = rtc_read_reg(0x00);
        min2  = rtc_read_reg(0x02);
        hour2 = rtc_read_reg(0x04);
        day2  = rtc_read_reg(0x07);
        mon2  = rtc_read_reg(0x08);
        year2 = rtc_read_reg(0x09);

        if (sec1 == sec2 && min1 == min2 && hour1 == hour2 &&
            day1 == day2 && mon1 == mon2 && year1 == year2) {
#if RTC_DEBUG_MODE == 1
            if (g_kapi && g_kapi->printk) {
                g_kapi->printk("[RTC-DBG] Tutarli okuma yakalandi (deneme=%d): raw=%02x-%02x-%02x %02x:%02x:%02x\n",
                             tries + 1, year2, mon2, day2, hour2, min2, sec2);
            }
#endif
            break;
        }

#if RTC_DEBUG_MODE == 1
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[RTC-DBG] Okuma farkli (deneme=%d), tekrar deneniyor...\n", tries + 1);
        }
#endif

        if (tries == 9) {
            if (g_kapi && g_kapi->printk) {
                g_kapi->printk("[RTC-DBG] HATA: 10 denemede tutarli RTC verisi alinamadi!\n");
            }
            return 0;
        }
    }

    uint8_t sec  = sec2;
    uint8_t min  = min2;
    uint8_t hour = hour2;
    uint8_t day  = day2;
    uint8_t mon  = mon2;
    uint8_t yr   = year2;

    if (!is_binary) {
        sec  = bcd_to_bin(sec);
        min  = bcd_to_bin(min);
        uint8_t hour_raw = hour;
        hour = bcd_to_bin((uint8_t)(hour_raw & 0x7F));
        day  = bcd_to_bin(day);
        mon  = bcd_to_bin(mon);
        yr   = bcd_to_bin(yr);

        if (!is_24h) {
            int pm = (hour_raw & 0x80) ? 1 : 0;
            if (pm && hour < 12) hour = (uint8_t)(hour + 12);
            if (!pm && hour == 12) hour = 0;
        }
    } else {
        if (!is_24h) {
            int pm = (hour & 0x80) ? 1 : 0;
            hour = (uint8_t)(hour & 0x7F);
            if (pm && hour < 12) hour = (uint8_t)(hour + 12);
            if (!pm && hour == 12) hour = 0;
        }
    }

    out->year  = (uint16_t)(2000 + yr);
    out->month = mon;
    out->day   = day;
    out->hour  = hour;
    out->min   = min;
    out->sec   = sec;

#if RTC_DEBUG_MODE == 1
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[RTC-DBG] Cozumlenen zaman: %02u-%02u-%04u %02u:%02u:%02u\n",
                     (uint32_t)out->day, (uint32_t)out->month, (uint32_t)out->year,
                     (uint32_t)out->hour, (uint32_t)out->min, (uint32_t)out->sec);
    }
#endif

    return 1;
}

__attribute__((visibility("default")))
__attribute__((used))
int rtc_control_impl(const char* command, void* arg, uint32_t arg_size) {
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[RTC KDF] Control cagirildi, komut: %s, arg=%p, size=%u\n",
                     command ? command : "NULL", arg, arg_size);
    }

    if (!command || !arg) {
        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[RTC-DBG] HATA: command veya arg NULL\n");
        }
        return -1;
    }

    if (strequal(command, "formatedTime_DD_MM_YYYY_HH_MM_SS")) {
        if (arg_size < 20) {
            if (g_kapi && g_kapi->printk) {
                g_kapi->printk("[RTC-DBG] HATA: arg_size yetersiz (%u < 20)\n", arg_size);
            }
            return -1;
        }

        rtc_datetime_t dt;
        if (rtc_read_datetime_impl(&dt)) {
            char* buf = (char*)arg;

            buf[0]  = (char)((dt.day / 10) + '0');
            buf[1]  = (char)((dt.day % 10) + '0');
            buf[2]  = '-';
            buf[3]  = (char)((dt.month / 10) + '0');
            buf[4]  = (char)((dt.month % 10) + '0');
            buf[5]  = '-';
            buf[6]  = (char)((dt.year / 1000) + '0');
            buf[7]  = (char)(((dt.year / 100) % 10) + '0');
            buf[8]  = (char)(((dt.year / 10) % 10) + '0');
            buf[9]  = (char)((dt.year % 10) + '0');
            buf[10] = ' ';
            buf[11] = (char)((dt.hour / 10) + '0');
            buf[12] = (char)((dt.hour % 10) + '0');
            buf[13] = ':';
            buf[14] = (char)((dt.min / 10) + '0');
            buf[15] = (char)((dt.min % 10) + '0');
            buf[16] = ':';
            buf[17] = (char)((dt.sec / 10) + '0');
            buf[18] = (char)((dt.sec % 10) + '0');
            buf[19] = '\0';

            if (g_kapi && g_kapi->printk) {
                g_kapi->printk("[RTC-DBG] Formatlanan zaman: '%s'\n", buf);
            }
            return 19;
        } else {
            if (g_kapi && g_kapi->printk) {
                g_kapi->printk("[RTC-DBG] HATA: rtc_read_datetime_impl basarisiz oldu\n");
            }
        }
    } else if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[RTC-DBG] Bilinmeyen kontrol komutu: '%s'\n", command);
    }

    return -1;
}

__attribute__((visibility("default")))
int driver_init(KernelAPI* kapi, KDF_Operations* ops) {
    g_kapi = kapi;

    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[KDF] RTC surucusu baslatiliyor... kapi=%p ops=%p\n", (void*)kapi, (void*)ops);
        g_kapi->printk("[RTC-DBG] rtc_control_impl sembol adresi=%p\n", (void*)rtc_control_impl);
    }

    if (ops) {
        ops->read    = NULL;
        ops->write   = NULL;
        ops->control = rtc_control_impl;

        if (g_kapi && g_kapi->printk) {
            g_kapi->printk("[RTC-DBG] ops->control atandi: %p\n", (void*)ops->control);
        }

        rtc_datetime_t boot_dt;
        if (rtc_read_datetime_impl(&boot_dt) && g_kapi && g_kapi->printk) {
            g_kapi->printk("[RTC-DBG] Init sirasinda okunan ilk saat: %02u-%02u-%04u %02u:%02u:%02u\n",
                         (uint32_t)boot_dt.day, (uint32_t)boot_dt.month, (uint32_t)boot_dt.year,
                         (uint32_t)boot_dt.hour, (uint32_t)boot_dt.min, (uint32_t)boot_dt.sec);
        }
    }

    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[KDF] RTC surucusu basariyla baslatildi!\n");
    }

    return 1;
}

__attribute__((visibility("default")))
void driver_exit(void) {
    if (g_kapi && g_kapi->printk) {
        g_kapi->printk("[RTC-DBG] RTC surucusu kaldiriliyor...\n");
    }
}