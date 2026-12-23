/* time_civil.c -- Gregorian dates from Unix seconds and back. Pure
 * arithmetic, also built into the applications (libfarfa). */
#include "kernel/time.h"

#define DAY_SECONDS 86400L
#define EPOCH_DAYS 719162L /* complete days from 0001-01-01 to 1970-01-01 */

static int valid_offset(int32_t minutes)
{
    return minutes >= -1440 && minutes <= 1440;
}

static int64_t year_start(int year)
{
    int64_t y = year - 1;
    return y * 365 + y / 4 - y / 100 + y / 400;
}

static int month_days(int year, int month)
{
    static const uint8_t lengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0))
        return 29;
    return lengths[month - 1];
}

time_t datetime_to_time(const struct datetime *dt)
{
    if (!dt || !dt->year || !dt->month || dt->month > 12 ||
        !dt->day || dt->day > month_days(dt->year, dt->month) ||
        dt->hour > 23 || dt->minute > 59 || dt->second > 59 ||
        !valid_offset(dt->tz_offset_min))
        return TIME_INVALID;

    int64_t days = year_start(dt->year) - EPOCH_DAYS + dt->day - 1;
    for (int m = 1; m < dt->month; ++m)
        days += month_days(dt->year, m);
    return days * DAY_SECONDS + dt->hour * 3600 + dt->minute * 60 +
           dt->second - dt->tz_offset_min * 60;
}

void time_to_datetime(time_t ts, int16_t tz_offset_min, struct datetime *out)
{
    if (!out)
        return;
    *out = (struct datetime){0};
    /* Check UTC bounds before adding the offset, even for INT64 extremes.
     * Shifting to year 1 keeps division and remainder nonnegative. */
    int64_t start = -EPOCH_DAYS * DAY_SECONDS - tz_offset_min * 60;
    if (!valid_offset(tz_offset_min) || ts < start ||
        ts >= start + year_start(65536) * DAY_SECONDS)
        return;
    int64_t days = (ts - start) / DAY_SECONDS;
    int seconds = (int)((ts - start) % DAY_SECONDS);
    out->weekday = (uint8_t)((days + 1) % 7); /* 0001-01-01 was Monday */

    /* Find the last January 1 at or before this day in at most 16 steps. */
    int year = 1, end = 65536;
    while (end - year > 1) {
        int mid = (year + end) / 2;
        if (year_start(mid) <= days)
            year = mid;
        else
            end = mid;
    }
    days -= year_start(year);
    int month = 1;
    while (days >= month_days(year, month)) {
        days -= month_days(year, month);
        ++month;
    }
    out->year = (uint16_t)year;
    out->month = (uint8_t)month;
    out->day = (uint8_t)(days + 1);
    out->hour = (uint8_t)(seconds / 3600);
    out->minute = (uint8_t)(seconds / 60 % 60);
    out->second = (uint8_t)(seconds % 60);
    out->tz_offset_min = tz_offset_min;
}
