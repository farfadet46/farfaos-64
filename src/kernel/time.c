/* Civil time above the kernel FILETIME clock. */
#include "kernel/time.h"
#include "kernel/klog.h"
#include "kernel/sched/mutex.h"
#ifdef KERNEL_TESTS
#include "kernel/sched/task.h"
#endif
#include "kernel/time/timezone.h"
#include "kernel/time/wall_clock.h"
#include "registry.h"

#define ZONE_PATH "SYSTEM\\DateTime"
#define ZONE_VALUE "TimezoneOffsetMin"
#define DAY_SECONDS 86400L
#define EPOCH_DAYS 719162L /* complete days from 0001-01-01 to 1970-01-01 */

static mutex_t zone_writer = MUTEX_INIT("civil_zone");

static int valid_offset(int32_t minutes)
{
    return minutes >= -1440 && minutes <= 1440;
}

static int32_t saved_offset(void)
{
    HKEY key;
    uint32_t raw;
    int32_t offset = 0;
    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, ZONE_PATH, 0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        if (RegGetDword(key, ZONE_VALUE, &raw) == ERROR_SUCCESS && valid_offset((int32_t)raw))
            offset = (int32_t)raw;
        RegCloseKey(key);
    }
    return offset;
}

#ifdef KERNEL_TESTS
static int boot_zone_loaded;
static struct thread *watched_writer;
static unsigned reports, locked_reports;
#endif

static void load_zone(void)
{
    /* Q81 excludes firmware GetTime at boot. Missing or invalid means UTC. */
    struct tz_info zone = { .bias_minutes = saved_offset() };
    timezone_set(&zone);
}

void time_init(void)
{
    load_zone();
#ifdef KERNEL_TESTS
    boot_zone_loaded = 1;
#endif
}

#ifdef KERNEL_TESTS
int time_test_loaded(void) { return boot_zone_loaded; }

static void note_zone_log(void);

/* Watch the reporting thread, including nested timezone_set diagnostics.
 * The mutex guard protects owner identity and this test observation. */
void time_test_watch_zone_log(void)
{
    uint64_t flags;
    spin_lock_irqsave(&zone_writer.guard, &flags);
    static const struct klog_info_probe probe = {
        "time", "Timezone set: bias=%d min, DST=%d min (%s)", note_zone_log
    };
    klog_test_probe_info(&probe);
    watched_writer = thread_current();
    reports = locked_reports = 0;
    spin_unlock_irqrestore(&zone_writer.guard, flags);
}

static void note_zone_log(void)
{
    uint64_t flags;
    spin_lock_irqsave(&zone_writer.guard, &flags);
    if (watched_writer && watched_writer == thread_current()) {
        reports++;
        if (atomic_read(&zone_writer.locked) &&
            zone_writer.owner_task == task_current()->pid &&
            zone_writer.owner_thread == watched_writer->id)
            locked_reports++;
    }
    spin_unlock_irqrestore(&zone_writer.guard, flags);
}

int time_test_zone_logged_unlocked(void)
{
    uint64_t flags;
    spin_lock_irqsave(&zone_writer.guard, &flags);
    int ok = reports == 1 && !locked_reports;
    watched_writer = NULL;
    klog_test_probe_info(NULL);
    spin_unlock_irqrestore(&zone_writer.guard, flags);
    return ok;
}


void time_test_reload_zone(void) { load_zone(); }

int32_t time_test_saved_offset(void)
{
    return saved_offset();
}
#endif

static long store_zone(int16_t offset_min, uint32_t access)
{
    HKEY key;
    long rc;
    struct tz_info zone = { .bias_minutes = offset_min };
    struct tz_info applied;
    if (!valid_offset(offset_min))
        return ERROR_INVALID_PARAMETER;

    /* Keep registry writes and snapshot publication in the same order.
     * Readers, including the clock interrupt, only use the atomic snapshot. */
    mutex_lock(&zone_writer);
    rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, ZONE_PATH, 0, access, &key);
    if (rc == ERROR_SUCCESS) {
        rc = RegSetDword(key, ZONE_VALUE, (uint32_t)(int32_t)offset_min);
        RegCloseKey(key);
        if (rc == ERROR_SUCCESS)
            applied = timezone_publish(&zone);
    }
    mutex_unlock(&zone_writer);
    if (rc == ERROR_SUCCESS)
        timezone_report(&zone, applied);
    return rc;
}

#ifdef KERNEL_TESTS
long time_test_readonly_zone(int16_t offset)
{
    return store_zone(offset, KEY_QUERY_VALUE);
}
#endif

void time_set_timezone(int16_t offset_min)
{
    long rc = store_zone(offset_min, KEY_SET_VALUE);
    if (rc != ERROR_SUCCESS && rc != ERROR_INVALID_PARAMETER)
        klog(LOG_WARN, "time", "Cannot store timezone offset (error %d)", (int64_t)rc);
}

time_t time_now(void)
{
    return (time_t)filetime_to_unix_seconds(KeQuerySystemTime());
}

time_t time_now_local(void)
{
    return (time_t)filetime_to_unix_seconds(filetime_to_local(KeQuerySystemTime()));
}

void time_set(time_t new_unix)
{
    if (new_unix >= 0 && (uint64_t)new_unix <= filetime_to_unix_seconds(FILETIME_MAX_PLAUSIBLE))
        KeSetSystemTime(filetime_from_unix_seconds((uint64_t)new_unix));
}

