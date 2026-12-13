// Host tests for the course-mode scheduler integration in schedule.cpp.
// LittleFS, NVS and audio are replaced by the host fakes; no hardware is used.
#include "host/Arduino.h"
#include "../server/src/course_param.h"
#include "host/LittleFS.h"
#include "host/Preferences.h"
#include <ArduinoJson.h>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iostream>
#include <string>
#include <vector>

extern "C" { bool gong_allocation_forbidden = false; }
// ASan provides its own operator new/delete interceptors; overriding them here
// would cause a duplicate-symbol link error. This test does not use the
// allocation-failure injection helpers, so the override is skipped when a
// sanitizer runtime is active.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_UNDEFINED__)
#define HOST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#define HOST_SANITIZED 1
#endif
#endif
#ifndef HOST_SANITIZED
void* operator new(size_t n) {
    if (host::forbidAllocation()) std::abort();
    if (host::failNewAfter() == 0) { host::failNewAfter() = -1; throw std::bad_alloc(); }
    if (host::failNewAfter() > 0) --host::failNewAfter();
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete[](void* p) noexcept { ::operator delete(p); }
#endif

void convertToJson(const String& src, ArduinoJson::JsonVariant dst) {
    dst.set(static_cast<const std::string&>(src));
}

#define time host_time
#include "../server/src/schedule.cpp"
#undef time

// ---- audio / system fakes ------------------------------------------------
static unsigned int audioCalls = 0;
static bool audioPlaying = false;

// Relay stubs: the scheduler must commit a gong only after the audio really
// started. gRelayStarts simulates relay_startCount(), gRelayPending the queue.
static uint32_t gTagSeq = 0;
static uint32_t gRelayPendingTag = 0;
static uint32_t gRelayLastTag = 0;
static bool     gDeferCallback = false;

static bool audioCallback(uint8_t, uint8_t, uint8_t, uint32_t* outTag) {
    ++audioCalls;
    const uint32_t tag = ++gTagSeq;
    if (outTag) *outTag = tag;
    if (gDeferCallback) { gRelayPendingTag = tag; return false; }
    gRelayPendingTag = 0;
    gRelayLastTag = tag;
    return true;
}

void logPrintf(const char*, ...) {}
bool mp3_isPlaying() { return audioPlaying; }
void mp3_stop() { audioPlaying = false; }
// schedule.cpp routes "stop everything" through relay_stop() (it also cancels a
// pending warm-up); the relay itself is exercised by run_relay_tests.py.
void relay_cancelPendingTag(uint32_t tag) {
    if (gRelayPendingTag == tag) gRelayPendingTag = 0;
}
void relay_stop() { audioPlaying = false; }
// Schedule asks the relay whether a queued gong actually started.
uint32_t relay_pendingTag() { return gRelayPendingTag; }
uint32_t relay_lastStartedTag() { return gRelayLastTag; }
// Ring of the last starts: a foreign start after ours must not hide ours.
uint32_t gRelayPrevTag = 0;
bool relay_wasStartedTag(uint32_t tag) {
    return tag != 0 && (tag == gRelayLastTag || tag == gRelayPrevTag);
}
bool mp3_trackExists(uint8_t) { return true; }
bool sys_fsOk() { return true; }
void sys_lock() {}
void sys_unlock() {}

// ---- helpers -------------------------------------------------------------
static int failures = 0;
static int checks = 0;

static void check(bool condition, const char* what) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cout << "  FAIL: " << what << "\n";
    }
}

static time_t atDate(int year, int month, int day, int hour = 3, int minute = 0, int second = 0) {
    std::tm t;
    std::memset(&t, 0, sizeof(t));
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_sec = second;
    t.tm_isdst = 0;
    return std::mktime(&t);
}

static void resetRuntime() {
    for (int i = 0; i < MAX_SCHEDULES; ++i) entries[i] = ScheduleEntry();
    count = 0;
    nextId = 1;
    lastFiredKey = -1;
    lastFiredMillis = 0;
    lastTimeLog = 0;
    activeDay = -1;
    activeDate = "";
    activeStore = active_day::Store(DAY_COUNT);
    executionRunning = false;
    publishedActive = 0;
    scheduleFileState = ScheduleFileState::Unprepared;
    loadedRecord = active_day::Record();
    loadedSource = active_day::Source::Error;
    schedPendingSave = false;
    firePrefs = Preferences();
    lastFireTs = 0;
    courseMode = false;
    courseRunning = false;
    courseSuspended = false;
    courseDayValid = false;
    courseDay = 0;
    courseLength = 0;
    courseGeneration = 0;
    courseCal = course_store::CalendarState();
    courseLastFire = course_store::LastFire();
    courseLastFireValid = false;
    courseTransitionPending = false;
    courseStore = course_store::CourseStore();
    courseStore.invalidateTemplates();
    gRelayPendingTag = 0;
    gRelayLastTag = 0;
    gRelayPrevTag = 0;
    gDeferCallback = false;
    onScheduleTrigger = audioCallback;
    audioCalls = 0;
    audioPlaying = false;
}

static void freshEnvironment() {
    setenv("TZ", "UTC", 1);
    tzset();
    host::nvs() = host::NvsModel();
    host::files().clear();
    host::fs() = host::FsFaults();
    resetRuntime();
}

static course::Course makeCourse(int days, int hour = 4, int minute = 0) {
    course::Course c;
    c.name = "test-course";
    c.generation = 1;
    for (int i = 0; i < days; ++i) {
        course::Day d;
        d.hasOwnEvents = true;
        course::Event e;
        e.id = 1;
        e.hour = (uint8_t)hour;
        e.minute = (uint8_t)minute;
        e.track = 1;
        e.loop = 1;
        e.volume = 10;
        e.enabled = true;
        e.description = "day" + std::to_string(i);
        d.events.push_back(e);
        c.days.push_back(d);
    }
    return c;
}

static bool applyCourse(const course::Course& c) {
    course_store::CourseStore store;
    std::string err;
    uint32_t gen = 0;
    course_store::CalendarState st;
    if (!store.applyCourse(c, gen, st, err)) {
        std::cout << "applyCourse failed: " << err << "\n";
        return false;
    }
    return true;
}

static bool readCalendar(course_store::CalendarState& out) {
    course_store::CourseStore store;
    std::string err;
    return store.loadCalendar(out, err);
}

// Simulates a reboot: keep NVS and LittleFS, reset RAM and run sched_setup().
static void reboot() {
    uint32_t gen = courseGeneration;
    uint8_t len = courseLength;
    (void)gen; (void)len;
    resetRuntime();
    sched_setup();
}

// ---- tests ---------------------------------------------------------------
static void test_boot_applied_no_calls() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(courseMode, "course mode entered");
    check(!courseRunning, "APPLIED course does not run");
    check(activeDay == -1, "no active day before activation");
    check(audioCalls == 0, "no calls before activation");
}

static void test_activate_day0_running() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    check(courseRunning, "course running after activation");
    check(activeDay == 0, "active day 0");
    check(count == 1, "one event loaded");
    check(entries[0].description == "day0", "day 0 event published");
    check(audioCalls == 0, "activation does not ring");
}

static void test_midnight_advance_day1() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 1, "advanced to day 1");
    check(entries[0].description == "day1", "day 1 event published");
}

static void test_wrap_last_to_zero() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(13), "activate day 13");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 0, "wrapped to day 0");
}

static void test_wrap_11_day_course() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(11)), "apply course");
    sched_setup();
    check(sched_activateDay(10), "activate day 10");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 0, "11-day course wrapped to day 0");
    host::clock() = atDate(2026, 11, 24, 3, 0);
    sched_check();
    check(activeDay == 1, "11-day course advanced to day 1");
}

static void test_month_and_year_boundary() {
    freshEnvironment();
    host::clock() = atDate(2026, 12, 31);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    host::clock() = atDate(2027, 1, 1, 3, 0);
    sched_check();
    check(activeDay == 1, "crossed month/year to day 1");
}

static void test_leap_day() {
    freshEnvironment();
    host::clock() = atDate(2024, 2, 28);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    host::clock() = atDate(2024, 2, 29, 3, 0);
    sched_check();
    check(activeDay == 1, "leap day day 1");
    host::clock() = atDate(2024, 3, 1, 3, 0);
    sched_check();
    check(activeDay == 2, "after leap day day 2");
}

static void test_length_one_always_zero() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(1)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    host::clock() = atDate(2026, 11, 25, 3, 0);
    sched_check();
    check(activeDay == 0, "length 1 stays on day 0");
}

static void test_length_47_wrap() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(47)), "apply course");
    sched_setup();
    check(sched_activateDay(46), "activate day 46");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 0, "length 47 wraps to day 0");
}

static void test_manual_activate_arbitrary() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(7), "activate day 7");
    check(activeDay == 7, "active day 7");
    check(entries[0].description == "day7", "day 7 event published");
    course_store::CalendarState cal;
    check(readCalendar(cal), "calendar readable");
    check(cal.day_index == 7, "calendar stores activated day");
    check(cal.activation_date == 20261122u, "calendar stores activation date");
    check((cal.flags & course_store::kRunning) != 0, "calendar flags running");
}

static void test_audio_defers_advance() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    audioPlaying = true;
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 0, "advance deferred while audio plays");
    audioPlaying = false;
    sched_check();
    check(activeDay == 1, "advance after audio ends");
}

static void test_midnight_event_skipped_after_audio() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    course::Course c = makeCourse(14, 0, 0);   // event at 00:00 every day
    check(applyCourse(c), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    audioPlaying = true;
    host::clock() = atDate(2026, 11, 23, 0, 0);
    sched_check();
    check(activeDay == 0, "00:00 event not fired while deferring");
    audioPlaying = false;
    host::clock() = atDate(2026, 11, 23, 0, 1);
    sched_check();
    check(activeDay == 1, "advanced after audio");
    check(audioCalls == 0, "missed 00:00 event not replayed");
}

static void test_no_catchup_after_reboot() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 12, 0);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    // Reboot at 12:00: the 04:00 event already passed and must not replay.
    audioCalls = 0;
    reboot();
    sched_check();
    check(audioCalls == 0, "no catch-up replay after reboot");
}

static void test_ordinary_edit_active_day() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    check(sched_addToDay(0, 5, 30, String("added"), 1, 1, 10), "add event to active day");
    check(count == 2, "RAM updated immediately");
    course_store::CourseStore store;
    std::string err;
    course_store::CourseMeta meta;
    check(store.loadMeta(courseGeneration, meta, err), "meta readable");
    course::Day d;
    check(store.loadDay(courseGeneration, 0, d, err), "day readable");
    check(d.events.size() == 2, "store updated for active day");
}

static void test_ordinary_edit_future_day() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    check(sched_addToDay(5, 6, 15, String("future"), 1, 1, 10), "add event to future day");
    check(count == 1, "RAM for active day unchanged");
    course_store::CourseStore store;
    std::string err;
    course::Day d;
    check(store.loadDay(courseGeneration, 5, d, err), "future day readable");
    check(d.events.size() == 2, "future day store updated");
}

static void test_last_fire_suppresses_repeat() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 4, 0);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    sched_check();
    check(audioCalls == 1, "event fired once");
    audioCalls = 0;
    reboot();
    sched_check();
    check(audioCalls == 0, "same event not repeated after reboot");
}

static void test_calendar_not_written_at_midnight() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    course_store::CalendarState before;
    check(readCalendar(before), "calendar before");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    course_store::CalendarState after;
    check(readCalendar(after), "calendar after");
    check(after.day_index == before.day_index, "day_index unchanged at midnight");
    check(after.activation_date == before.activation_date, "activation date unchanged");
}

static void test_last_fire_separate_key() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 4, 0);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    sched_check();
    course_store::CourseStore store;
    course_store::LastFire lf;
    std::string err;
    check(store.loadLastFire(lf, err), "last_fire stored separately");
    check(lf.generation == courseGeneration, "last_fire generation");
    check(lf.date == 20261122u, "last_fire date");
}

static void test_47_day_simulation() {
    freshEnvironment();
    const int baseDay = 1;
    host::clock() = atDate(2026, 11, baseDay);
    check(applyCourse(makeCourse(47)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    for (int i = 0; i < 47; ++i) {
        host::clock() = atDate(2026, 11, baseDay + i, 3, 0);
        sched_check();
        if (activeDay != i) {
            std::cout << "  day " << i << " got " << activeDay << "\n";
            check(false, "47-day sequence");
        }
    }
    host::clock() = atDate(2026, 11, baseDay + 47, 3, 0);
    sched_check();
    check(activeDay == 0, "47-day cycle wraps to 0");
}

static void test_event_fires_at_time() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 4, 0);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    sched_check();
    check(audioCalls == 1, "event fired at 04:00");
}

// The course length comes only from the JSON: 10 and 20 days must wrap to 00
// with no special rules for the last day.
static void test_wrap_10_day_course() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(10)), "apply 10-day course");
    sched_setup();
    check(sched_activateDay(9), "activate day 9 of 10");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 0, "10-day course wraps 09 -> 00");
    check(entries[0].description == "day0", "day 0 published after the wrap");
}

static void test_wrap_20_day_course() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(20)), "apply 20-day course");
    sched_setup();
    check(sched_activateDay(19), "activate day 19 of 20");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 0, "20-day course wraps 19 -> 00");
}

// A reboot in the middle of a course keeps the bound day, and the cyclic index
// still follows the activation date afterwards.
static void test_reboot_midcourse_keeps_day() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 12, 0);
    check(applyCourse(makeCourse(20)), "apply 20-day course");
    sched_setup();
    check(sched_activateDay(7), "activate day 7");
    reboot();
    check(courseMode && courseRunning, "course resumed after the reboot");
    check(activeDay == 7, "mid-course day kept across the reboot");
    host::clock() = atDate(2026, 11, 25, 3, 0);
    sched_check();
    check(activeDay == 10, "7 + 3 civil days = day 10");
}

static std::string courseJsonV2(int days) {
    std::string error;
    return course::toJsonV2(makeCourse(days), true, error);
}

// Replacing the course through the GUI path (validate -> import -> apply) must
// not auto-activate, and the new length drives the day cycle.
static void test_replace_course_different_length() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCourse(makeCourse(14)), "apply initial 14-day course");
    sched_setup();
    check(sched_activateDay(5), "activate day 5 of 14");
    check(audioCalls == 0, "activation itself does not ring");

    const std::string json = courseJsonV2(20);
    course_editor::Inspection inspection;
    std::string err;
    check(course_editor::inspectCourse(json, inspection, err), "validate 20-day JSON");
    check(inspection.length == 20, "validation reports 20 days");
    check(course_editor::importCourse(json, err), "import 20-day course");
    check(sched_courseApply(), "scheduler applies 20-day draft once");
    check(!course_editor::applyDraft(err), "20-day course cannot be republished without draft");
    check(courseMode && !courseRunning, "replaced course is APPLIED, not running");
    check(activeDay == -1, "no active day after the replacement");
    host::clock() = atDate(2026, 11, 23, 4, 0);
    sched_check();
    check(audioCalls == 0, "replaced course did not ring before Activate");

    check(sched_activateDay(19), "activate day 19 of the new 20-day course");
    check(courseLength == 20, "new course length is 20");
    check(activeDay == 19, "day 19 bound");
    host::clock() = atDate(2026, 11, 24, 3, 0);
    sched_check();
    check(activeDay == 0, "new 20-day course wraps 19 -> 00");
}

// A fresh JSON-driven installation ships legacy day files but has no course and
// no legacy binding: it must wait silently instead of playing Day 00.
static void test_no_course_waits() {
    freshEnvironment();
    host::files()["/day00.conf"] = "[]";   // part of the flashed LittleFS image
    host::clock() = atDate(2026, 11, 22, 4, 0);
    sched_setup();
    check(std::string(sched_runMode()) == "waiting", "run mode is not waiting");
    check(!sched_courseEnabled(), "no published course is reported as enabled");
    check(!sched_isRunning(), "waiting device reports running");
    check(activeDay == -1, "waiting device has an active day");
    sched_check();
    check(audioCalls == 0, "waiting device rang the legacy schedule");
}

// A published course is APPLIED until the operator activates a day.
static void test_published_course_needs_manual_activation() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCourse(makeCourse(10)), "apply 10-day course");
    sched_setup();
    check(std::string(sched_runMode()) == "course", "run mode is not course");
    check(sched_courseEnabled(), "published course is not enabled");
    check(!courseRunning, "APPLIED course is running");
    host::clock() = atDate(2026, 11, 22, 4, 0);
    sched_check();
    check(audioCalls == 0, "APPLIED course rang before Activate");
    check(sched_activateDay(9), "activate day 9");
    check(std::string(sched_runMode()) == "course", "run mode changed after activation");
    host::clock() = atDate(2026, 11, 23, 4, 0);
    sched_check();
    check(audioCalls == 1, "activated course did not ring on the wrapped day 0");
}

// ---- runner --------------------------------------------------------------
struct TestCase { const char* name; void (*fn)(); };

// Stage C: the scheduler's day editors copy a reference day before changing it.
static void test_cow_scheduler_edits_reference_day() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);

    // Mixed tpl1 generation: day 0 has its own events (so boot and activation
    // work before stage E), days 1..3 reference the shared template.
    course::Course c;
    c.name = "cow-course";
    for (int i = 0; i < 4; ++i) {
        course::Event e;
        e.id = static_cast<std::uint32_t>(i + 1);
        e.hour = static_cast<std::uint8_t>(5 + i);
        e.minute = 0;
        e.track = 1;
        e.loop = 1;
        e.volume = 10;
        e.enabled = true;
        e.description = "tpl" + std::to_string(i);
        c.templates["practice"].push_back(e);
    }
    course::Day day0;
    day0.hasOwnEvents = true;
    {
        course::Event e;
        e.id = 1;
        e.hour = 4;
        e.minute = 0;
        e.track = 1;
        e.loop = 1;
        e.volume = 10;
        e.enabled = true;
        e.description = "day0";
        day0.events.push_back(e);
    }
    c.days.push_back(day0);
    for (int d = 1; d < 4; ++d) {
        course::Day day;
        day.templateName = "practice";
        c.days.push_back(day);
    }

    course_store::CourseStore store;
    std::uint32_t generation = 0;
    course_store::CalendarState state;
    std::string err;
    check(store.applyCompactCourse(c, generation, state, err),
          "compact apply failed");

    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    check(courseRunning && activeDay == 0, "day 0 active");

    // Drop the cache the way a fresh boot would (stage E loads it at boot):
    // editing a reference day must fetch the set itself.
    courseStore.invalidateTemplates();
    check(store.cachedTemplateGeneration() == 0, "cache not cleared for the test");

    // Add to a reference day: only that day may gain the event.
    check(sched_addToDay(2, 21, 30, String("cow"), 1, 1, 10),
          "add to reference day failed");
    course::Day day2;
    check(store.loadDay(generation, 2, day2, err), "day 2 load failed");
    check(day2.events.size() == 5, "added event not stored on day 2");
    course::Day day1;
    check(store.loadDay(generation, 1, day1, err), "day 1 load failed");
    check(day1.events.size() == 4, "adding to day 2 changed day 1");

    // Edit and delete on other reference days.
    check(sched_editInDay(1, 1, 5, 30, String("edited"), 1, 1, true, 10),
          "edit reference day failed");
    check(sched_delFromDay(3, 4), "delete from reference day failed");

    // Reboot at the store level: the individual days and the shared template
    // must survive exactly as written.
    host::nvs().reboot();
    store.invalidateTemplates();
    check(store.prepareTemplates(generation, err), "prepare after reboot failed");

    course::Day reread2;
    check(store.loadDay(generation, 2, reread2, err), "day 2 after reboot failed");
    check(reread2.events.size() == 5, "individual events lost across the reboot");
    course::Day reread1;
    check(store.loadDay(generation, 1, reread1, err), "day 1 after reboot failed");
    check(reread1.events.size() == 4, "edit lost across the reboot");
    check(reread1.events[0].hour == 5 && reread1.events[0].minute == 30,
          "edited time lost across the reboot");
    course::Day reread3;
    check(store.loadDay(generation, 3, reread3, err), "day 3 after reboot failed");
    check(reread3.events.size() == 3, "delete lost across the reboot");
    course::Day reread0;
    check(store.loadDay(generation, 0, reread0, err), "day 0 after reboot failed");
    check(reread0.events.size() == 1, "the active day changed");

    // The shared template is still the source for days nobody touched.
    check(host::files()["/course/g" + std::to_string(generation) + "/d02.json"]
                  .find("\"events\"") != std::string::npos,
          "day 2 was not materialised");
    // And the live schedule did not need a second activation.
    check(courseRunning && activeDay == 0, "active day lost after day edits");
    check(count == 1 && entries[0].description == "day0",
          "the live day changed while editing other days");
}

// ---- stage E: template (layout=tpl1) courses in the scheduler -------------

static course::Course makeTemplateCourse(int days, int perTemplate, int templateCount) {
    course::Course c;
    c.name = "tpl-course";
    for (int t = 0; t < templateCount; ++t) {
        const std::string name = "t" + std::to_string(t);
        for (int e = 0; e < perTemplate; ++e) {
            course::Event ev;
            ev.id = static_cast<std::uint32_t>(e + 1);
            ev.hour = static_cast<std::uint8_t>(5 + e);
            ev.minute = 0;
            ev.track = 1;
            ev.loop = 1;
            ev.volume = 10;
            ev.enabled = true;
            ev.description = name + "-" + std::to_string(e);
            c.templates[name].push_back(ev);
        }
    }
    for (int d = 0; d < days; ++d) {
        course::Day day;
        day.templateName = "t" + std::to_string(d % templateCount);
        c.days.push_back(day);
    }
    return c;
}

static bool applyCompact(const course::Course& c) {
    course_store::CourseStore store;
    std::uint32_t gen = 0;
    course_store::CalendarState st;
    std::string err;
    if (!store.applyCompactCourse(c, gen, st, err)) {
        std::cout << "applyCompactCourse failed: " << err << "\n";
        return false;
    }
    return true;
}

static void test_tpl_apply_activate_and_ring() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22);
    check(applyCompact(makeTemplateCourse(14, 4, 3)), "apply compact course");
    sched_setup();
    check(courseMode, "template course enters course mode");
    check(!courseRunning, "APPLIED template course does not run");
    check(activeDay == -1, "no active day before Activate");
    check(audioCalls == 0, "no calls before Activate");
    check(sched_dayCount() == 14, "course length from the template course");
    check(sched_activateDay(7), "activate day 7");
    check(courseRunning && activeDay == 7, "day 7 running");
    check(count == 4, "template events published");
    check(entries[0].description == "t1-0", "day 7 uses template t1");
    host::clock() = atDate(2026, 11, 22, 5, 0);
    sched_check();
    check(audioCalls == 1, "template event rang");
}

static void test_tpl_reboot_midnight_and_wrap() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 12, 0);
    check(applyCompact(makeTemplateCourse(14, 3, 3)), "apply");
    sched_setup();
    check(sched_activateDay(7), "activate day 7");
    reboot();
    check(courseMode && courseRunning, "running after reboot");
    check(activeDay == 7, "day 7 restored after reboot");
    check(count == 3, "day 7 events restored");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 8, "midnight advanced to day 8");
    host::clock() = atDate(2026, 11, 29, 3, 0);   // 7 + 7 days
    sched_check();
    check(activeDay == 0, "14-day course wrapped 13 -> 00");
}

static void test_tpl_draft_browsing_keeps_running() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(14, 3, 3)), "apply active");
    sched_setup();
    check(sched_activateDay(2), "activate day 2");
    check(courseRunning && activeDay == 2, "running day 2");
    course_store::CourseStore store;
    const std::uint32_t active = courseGeneration;

    // A different template course lands in the draft generation.
    course::Course other = makeTemplateCourse(10, 5, 2);
    other.name = "draft course";
    std::string draftError;
    const std::string draftJson = course::toJsonV2(other, false, draftError);
    check(!draftJson.empty(), "draft JSON build failed");
    check(course_editor::importCourseAuto(draftJson, draftError),
          "compact draft import failed");

    // Browsing the draft resolves from the draft slot...
    std::string dayJson;
    std::string err;
    check(course_editor::dayJson(0, dayJson, err), "draft day readable");
    check(dayJson.find("t0-0") != std::string::npos, "draft day used the wrong template");

    // ...and the running generation still resolves through its own set.
    check(store.prepareActiveTemplates(active, err), "active templates still loaded");
    check(store.cachedTemplateGeneration() == active, "active slot was evicted");
    course::Day day;
    check(store.loadDay(active, 2, day, err), "active day still loadable");
    check(day.events.size() == 3, "active day events intact");

    // The live schedule was not disturbed.
    check(courseRunning && activeDay == 2 && count == 3, "live day changed");
    host::clock() = atDate(2026, 11, 22, 5, 0);
    sched_check();
    check(audioCalls == 1, "active schedule stopped ringing after draft browsing");
}

static void test_tpl_edit_draft_and_active_day() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(14, 3, 3)), "apply");
    sched_setup();
    check(sched_activateDay(2), "activate day 2");

    // Edit a *different* day of the active generation (copy-on-write).
    check(sched_addToDay(5, 21, 0, String("extra"), 1, 1, 10),
          "edit of another day failed");
    check(count == 3, "live day changed by editing another day");
    course::Day other;
    std::string err;
    course_store::CourseStore store;
    check(store.loadDay(courseGeneration, 5, other, err), "day 5 load");
    check(other.events.size() == 4, "day 5 did not get the event");
    course::Day neighbour;
    check(store.loadDay(courseGeneration, 6, neighbour, err), "day 6 load");
    check(neighbour.events.size() == 3, "day 6 changed");

    // Editing the active day needs no second activation.
    check(sched_addToDay(2, 22, 0, String("live extra"), 1, 1, 10),
          "edit of the active day failed");
    check(count == 4, "active day RAM not updated");
    check(courseRunning, "still running after editing the active day");
    check(sched_dayCount() == 14, "length unchanged");
}

static void test_tpl_republish_other_length() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(14, 3, 3)), "apply 14");
    sched_setup();
    check(sched_activateDay(7), "activate 7");
    check(courseRunning, "running");

    // A new 10-day course is published through the operational path while the
    // old one runs.
    course::Course next = makeTemplateCourse(10, 2, 2);
    std::string buildError;
    const std::string json = course::toJsonV2(next, false, buildError);
    check(!json.empty(), "10-day JSON build");
    check(course_editor::importCourseAuto(json, buildError), "import 10-day course");
    check(sched_courseApply(), "apply 10-day course");
    check(!courseRunning, "republished course does not run");
    check(courseCal.course_length == 10, "new length stored");
    check(courseGeneration != 0, "new generation active");
    check(audioCalls == 0, "no calls after republish");
    check(sched_activateDay(9), "activate day 9 of 10");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 0, "10-day course wraps 9 -> 0");
}

static void test_tpl_missing_templates_suspends() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(14, 3, 2)), "apply");
    sched_setup();
    check(sched_activateDay(1), "activate day 1");
    const std::uint32_t gen = courseGeneration;
    host::files().erase("/course/g" + std::to_string(gen) + "/templates.json");

    reboot();
    check(courseMode, "still course mode");
    check(!courseRunning, "a course without templates must not run");
    check(!schedulerReady(), "scheduler not ready");
    check(audioCalls == 0, "no events executed without templates");
    course_store::CalendarState cal;
    check(readCalendar(cal), "calendar readable");
    check((cal.flags & course_store::kSuspended) != 0, "state marked SUSPENDED");
    check((cal.flags & course_store::kApplied) != 0, "course still APPLIED");
}

static void test_tpl_corrupt_templates_suspends() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(14, 3, 2)), "apply");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    const std::uint32_t gen = courseGeneration;
    std::string& raw = host::files()["/course/g" + std::to_string(gen) + "/templates.json"];
    raw[raw.size() - 2] = (raw[raw.size() - 2] == 'x') ? 'y' : 'x';

    reboot();
    check(!courseRunning && !schedulerReady(), "corrupt CRC must not run");
    check(audioCalls == 0, "no events with a corrupt template file");
    course_store::CalendarState cal;
    check(readCalendar(cal), "calendar readable");
    check((cal.flags & course_store::kSuspended) != 0, "SUSPENDED after corrupt CRC");
}

// A day file that cannot be read must suspend instead of running wrong events.
static void test_audit_corrupt_day_suspends() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(7, 3, 2)), "apply");
    sched_setup();
    check(sched_activateDay(2), "activate day 2");
    const std::uint32_t gen = courseGeneration;
    std::string& raw = host::files()["/course/g" + std::to_string(gen) + "/d02.json"];
    raw = "CRC32 00000000\n{\"format\":\"gong-course\"";

    reboot();
    check(courseMode, "course mode after corrupt day");
    check(!courseRunning && !schedulerReady(), "corrupt day must not run");
    check(audioCalls == 0, "no events from a corrupt day");
    course_store::CalendarState cal;
    check(readCalendar(cal), "calendar readable");
    check((cal.flags & course_store::kSuspended) != 0, "SUSPENDED after a corrupt day");
    check((cal.flags & course_store::kApplied) != 0, "course still APPLIED");
}

// The midnight switch must not publish a half-broken next day.
static void test_audit_midnight_broken_next_day() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(7, 3, 2)), "apply");
    sched_setup();
    check(sched_activateDay(2), "activate day 2");
    check(courseRunning, "running day 2");
    const std::uint32_t gen = courseGeneration;
    std::string& next = host::files()["/course/g" + std::to_string(gen) + "/d03.json"];
    next = "CRC32 00000000\nnot json";

    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(!schedulerReady(), "a broken next day must not become active");
    check(audioCalls == 0, "no calls while the next day is broken");
    course_store::CalendarState cal;
    check(readCalendar(cal), "calendar readable");
    check((cal.flags & course_store::kSuspended) != 0, "SUSPENDED at midnight");
}

// Calendar semantics for the extremes of the supported range.
static void test_audit_length_one_and_47() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(1, 2, 1)), "apply 1 day");
    sched_setup();
    check(sched_activateDay(0), "activate day 0 of 1");
    host::clock() = atDate(2026, 11, 29, 3, 0);
    sched_check();
    check(activeDay == 0, "a 1-day course stays on day 0");
    check(courseRunning, "1-day course keeps running");

    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(47, 2, 2)), "apply 47 days");
    sched_setup();
    check(sched_activateDay(46), "activate day 46 of 47");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 0, "47-day course wraps 46 -> 00");
}

// A draft import while a course is running must not disturb the schedule.
static void test_audit_import_during_running() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCompact(makeTemplateCourse(14, 3, 3)), "apply active");
    sched_setup();
    check(sched_activateDay(2), "activate day 2");
    check(courseRunning && count == 3, "running day 2");

    course::Course other = makeTemplateCourse(10, 5, 2);
    other.name = "other";
    std::string buildError;
    const std::string json = course::toJsonV2(other, false, buildError);
    check(!json.empty(), "draft JSON build");
    check(course_editor::importCourseAuto(json, buildError), "draft import");

    // The running generation still resolves, and midnight still advances.
    check(courseRunning && activeDay == 2 && count == 3, "live day disturbed");
    host::clock() = atDate(2026, 11, 23, 3, 0);
    sched_check();
    check(activeDay == 3, "midnight advance after a draft import");
    check(count == 3 && schedulerReady(), "next day published after a draft import");
    host::clock() = atDate(2026, 11, 23, 5, 0);
    sched_check();
    check(audioCalls == 1, "schedule stopped ringing after a draft import");
}

// ── Relay pre-warm helper ──────────────────────────────────────────────────
// sched_msToNext() is the only thing the relay uses; the schedule itself must
// not change because of it.
static void test_msToNext_lifecycle() {
    freshEnvironment();
    check(sched_msToNext() == -1, "no course: nothing to pre-warm");

    host::clock() = atDate(2026, 11, 22, 3, 58);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_msToNext() == -1, "APPLIED (not activated): nothing will ring");

    check(sched_activateDay(0), "activate day 0");
    const long ms = sched_msToNext();
    check(ms == 2L * 60L * 1000L, "03:58 → 120000 ms to 04:00");

    // Nothing is left today, but the SAME event exists tomorrow: the pre-warm
    // target must cross midnight instead of disappearing.
    host::clock() = atDate(2026, 11, 22, 4, 0);
    sched_check();
    check(sched_msToNext() == 24L * 60L * 60L * 1000L, "next event is tomorrow 04:00");
}

static void test_msToNext_ignores_disabled_and_suspended_course() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCourse(makeCourse(2)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    check(sched_msToNext() == 60L * 60L * 1000L, "one hour to 04:00");

    // Disabling today's event: the next target is tomorrow 04:00 (25 h ahead).
    check(sched_edit(1, 4, 0, "day0", 1, 1, false, 10), "disable the event");
    check(sched_msToNext() == 25L * 60L * 60L * 1000L,
          "today disabled, tomorrow 04:00 still scheduled (25 h)");

    // A SUSPENDED course does not execute, so it must not pre-warm either.
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCourse(makeCourse(2)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    courseSuspended = true;
    courseRunning = false;
    check(sched_msToNext() == -1, "suspended: no pre-warm");
}

// ── Deferred fire (relay warm-up) ──────────────────────────────────────────
static void test_deferred_fire_commits_after_start() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 4, 0);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");

    audioCalls = 0;
    gDeferCallback = true;                 // relay is cold: the gong is queued
    sched_check();
    check(audioCalls == 1, "trigger invoked");
    sched_check();                         // same minute: no repeat while queued
    check(audioCalls == 1, "no repeat while queued");

    gRelayPrevTag = gRelayPendingTag;      // our track really started
    gRelayLastTag = gRelayPendingTag;
    gRelayPendingTag = 0;
    gDeferCallback = false;
    sched_check();                         // deferred fire resolves + commits

    resetRuntime();                        // reboot in the same minute
    sched_setup();
    sched_check();
    check(audioCalls == 0, "watermark committed: no replay after reboot");
}

static void test_deferred_fire_not_credited_to_foreign_start() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 4, 0);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");

    audioCalls = 0;
    gDeferCallback = true;
    sched_check();                         // our gong is queued (tag T)
    check(audioCalls == 1, "trigger invoked");

    // Another request (web/button) replaces the queue and starts instead.
    gRelayPendingTag = 0;
    gRelayLastTag = 999;
    gDeferCallback = false;
    sched_check();                         // must NOT credit our event

    resetRuntime();                        // reboot in the same minute
    sched_setup();
    sched_check();
    check(audioCalls == 1, "foreign start must not mark our event as fired");
}

static void test_own_start_survives_a_later_foreign_start() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 4, 0);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");

    audioCalls = 0;
    gDeferCallback = true;
    sched_check();
    const uint32_t ours = gRelayPendingTag;
    check(ours != 0, "queued with a tag");

    // OUR gong starts...
    gRelayPrevTag = ours;
    gRelayLastTag = ours;
    gRelayPendingTag = 0;
    gDeferCallback = false;
    // ...and another track starts before the next sched_check().
    gRelayPrevTag = ours;
    gRelayLastTag = ours + 1;
    sched_check();                       // must still credit our event

    resetRuntime();
    sched_setup();
    sched_check();
    check(audioCalls == 0, "our started gong stays marked after a later foreign start");
}

static void test_deferred_fire_cancelled_is_not_marked() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 4, 0);
    check(applyCourse(makeCourse(14)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");

    audioCalls = 0;
    gDeferCallback = true;
    sched_check();                         // queued
    check(audioCalls == 1, "trigger invoked");

    gRelayPendingTag = 0;                  // STOP cancelled the warm-up
    gDeferCallback = false;
    sched_check();                         // resolves as cancelled, no watermark

    resetRuntime();                        // reboot in the same minute
    sched_setup();
    sched_check();
    check(audioCalls == 1, "cancelled gong is not marked: it rings after reboot");
}

// ── Pre-warm target against the absolute schedule time ──────────────────────
static void test_prewarm_offsets_at_absolute_time() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 12, 14, 48);
    check(applyCourse(makeCourse(3, 12, 15)), "apply 12:15 course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    check(sched_msToNext() == 12000, "12:14:48 -> 12000 ms (warm-up 12 s)");

    host::clock() = atDate(2026, 11, 22, 12, 14, 57);
    check(sched_msToNext() == 3000, "12:14:57 -> 3000 ms (warm-up 3 s)");

    host::clock() = atDate(2026, 11, 22, 12, 14, 40);
    check(sched_msToNext() == 20000, "12:14:40 -> 20000 ms (warm-up 20 s)");

    // RTC corrected backwards: the target is recomputed, not remembered.
    host::clock() = atDate(2026, 11, 22, 12, 14, 0);
    check(sched_msToNext() == 60000, "backward RTC correction -> 60 s");

    // ...and forward: the gong already passed, next one is tomorrow.
    host::clock() = atDate(2026, 11, 22, 12, 15, 1);
    check(sched_msToNext() == 86399000L, "just after the gong -> tomorrow 12:15");
}

static void test_prewarm_crosses_midnight() {
    freshEnvironment();
    course::Course c = makeCourse(2, 4, 0);
    c.days[1].events[0].hour = 0;          // tomorrow starts with 00:00
    c.days[1].events[0].minute = 0;
    host::clock() = atDate(2026, 11, 22, 23, 59, 48);
    check(applyCourse(c), "apply midnight course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    check(sched_msToNext() == 12000, "23:59:48 -> 12000 ms to 00:00 next day");
}

static void test_prewarm_target_survives_reboot() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 12, 14, 48);
    check(applyCourse(makeCourse(3, 12, 15)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    resetRuntime();                        // reboot right before the event
    host::clock() = atDate(2026, 11, 22, 12, 14, 50);
    sched_setup();
    check(sched_msToNext() == 10000, "after a reboot: still 10 s to the gong");
}

static void test_ms_to_next_wraps_last_day() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 23, 0);
    check(applyCourse(makeCourse(1, 0, 0)), "single-day course with 00:00");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    // Last day → day 0 again: the next 00:00 is today's, one hour away.
    check(sched_msToNext() == 3600000L, "cyclic course keeps the next 00:00 target");
}

static void test_deferred_cancelled_by_event_edit() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 4, 0);
    check(applyCourse(makeCourse(3)), "apply course");
    sched_setup();
    check(sched_activateDay(0), "activate day 0");
    audioCalls = 0;
    gDeferCallback = true;
    sched_check();                       // queued (relay cold)
    const uint32_t tag = gRelayPendingTag;
    check(tag != 0, "queued with a tag");

    // The operator disables the event while the amp is warming up.
    check(sched_edit(1, 4, 0, "day0", 1, 1, false, 10), "disable during warm-up");
    check(gRelayPendingTag == 0, "queued start cancelled by the edit");
    gDeferCallback = false;
    sched_check();
    resetRuntime();
    sched_setup();
    sched_check();
    check(audioCalls == 0, "cancelled gong never rings");
}

static void test_storage_faults() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCourse(makeCourse(14)), "seed");
    sched_setup();
    check(sched_activateDay(0), "activate");
    std::string err;
    const auto base = "/course/g" + std::to_string(courseGeneration) + "/d00";
    check(LittleFS.rename((base+".json").c_str(), (base+".bak").c_str()), "cut");
    reboot();
    check(courseRunning && count==1, "D01 boot backup");
    host::files()["/course/pending_gen"]=std::to_string(courseGeneration)+"\n";
    courseStore.reclaimPendingGeneration(err);
    check(host::files().count(base+".json"), "D04 protected active");
    host::files()["/course/g88/d00.json"]="test";
    host::fs().removeErrorPath="/course/g88/d00.json";
    check(!courseStore.deleteGeneration(88,err), "D06 remove failure");
    host::fs().failMkdir=true;
    uint32_t g=0;
    check(!courseStore.createGeneration(g,err), "D07 mkdir failure");
    host::fs().failMkdir=false;
    host::fs().capacity=0;
    check(!courseStore.createGeneration(g,err), "full filesystem");
}

static void test_transaction_cuts() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCourse(makeCourse(14)), "seed");
    sched_setup();
    check(sched_activateDay(0), "activate");
    const auto original=courseGeneration;
    const auto json=courseJsonV2(3);
    std::string previousError;
    check(course_editor::importCourseAuto(courseJsonV2(5),previousError),"confirmed prior draft");
    const auto originalFiles=host::files();
    const auto originalDirs=host::fs().dirs;
    const auto originalNvs=host::nvs();
    for (unsigned edge=0;edge<2;++edge) {
        for (auto fault : {host::Action::CutBefore,host::Action::CutAfter}) {
            host::fs().dirs=originalDirs; host::files()=originalFiles;
            host::nvs()=originalNvs;
            reboot();
            host::nvs().inject("commit","course_state",fault,edge);
            std::string why;
            try {
                if (course_editor::importCourseAuto(json,why)) course_editor::applyDraft(why);
            } catch (const host::PowerCut&) {}
            check(!host::nvs().fault.armed,"NVS cut reached");
            host::nvs().reboot();
            reboot();
            const bool switched=edge==1 && fault==host::Action::CutAfter;
            course_editor::Info state;
            check(course_editor::info(state,why) && state.draftDirty==!switched &&
                  state.length==(!edge && fault==host::Action::CutBefore ? 5 : 3),"exact draft at NVS cut");
            check(switched ? (!courseRunning && !courseCal.backup_generation && !courseStore.generationExists(original)) :
                  (courseRunning && courseGeneration==original),"NVS cut preserves consistent state");
        }
    }
    host::fs().dirs=originalDirs; host::files()=originalFiles;
    host::nvs()=originalNvs;
    reboot();
    std::string err;
    using Snapshot=std::pair<std::map<std::string,std::string>,host::NvsModel>;
    std::vector<Snapshot> cuts;
    std::vector<std::set<std::string>> dirs;
    host::fs().checkpoint=[&](){ cuts.emplace_back(host::files(),host::nvs()); dirs.push_back(host::fs().dirs); };
    check(course_editor::importCourseAuto(json,err), "import");
    cuts.emplace_back(host::files(),host::nvs()); dirs.push_back(host::fs().dirs);
    check(course_editor::applyDraft(err), "switch");
    host::fs().checkpoint=nullptr;
    cuts.emplace_back(host::files(),host::nvs()); dirs.push_back(host::fs().dirs);
    for (auto& cut:cuts) {
        host::fs().dirs=dirs[&cut-cuts.data()];
        host::files()=cut.first;
        host::nvs()=cut.second;
        host::nvs().reboot();
        reboot();
        check(courseGeneration==original ? courseRunning && courseLength==14 :
              !courseRunning && courseLength==3 && !courseCal.backup_generation && !courseStore.generationExists(original),
              "consistent recovery");
        check(courseStore.validateGeneration(courseGeneration,courseLength,err), "committed course intact");
    }
    for (int phase=0;phase<2;++phase) for (int i=0;i<1000;++i) {
        if (!course_editor::importCourseAuto(json,err) || courseStore.generationCount()!=2 ||
            host::fs().dirs.size()!=3 || host::files().size()!=10 ||
            (phase && (!course_editor::applyDraft(err) || courseStore.generationCount()!=1 ||
                       host::fs().dirs.size()!=2 || host::files().size()!=5))) {
            check(false,("slot stress: "+err).c_str()); return;
        }
        host::nvs().trace.clear();
    }
    check(courseStore.generationCount()==1,"only active");
}

static void test_boundary_faults() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCourse(makeCourse(14)), "seed");
    sched_setup();
    check(sched_activateDay(0), "activate");
    host::clock()=atDate(2026,11,21,4,0);
    sched_check();
    check(audioCalls==0 && courseSuspended,"D03 no early trigger");
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCourse(makeCourse(14)), "seed");
    sched_setup();
    check(sched_activateDay(0), "activate");
    host::fs().failWrite=true;
    check(sched_addToDay(0,5,30,String("added"),1,1,10),"RAM edit");
    host::clock()=atDate(2026,11,23,3,0);
    sched_check();
    host::fs().failWrite=false;
    sched_check();
    course::Day old;
    std::string err;
    check(courseStore.loadDay(courseGeneration,0,old,err) && old.events.size()==2 && activeDay==1,"D02 edit persisted");
    host::clock()=atDate(2026,11,23,9,0);
    (void)sched_msToNext();
    auto reads=host::fs().reads;
    (void)sched_msToNext();
    check(host::fs().reads==reads,"D10 stable tomorrow");
    onScheduleTrigger=[](uint8_t,uint8_t,uint8_t,uint32_t* tag)->bool{ *tag=99; return false; };
    host::clock()=atDate(2026,11,24,4,0);
    sched_check();
    check(!deferred.active,"D09 refused not queued");
}

static void test_storage_interleaving() {
    freshEnvironment();
    host::clock()=atDate(2028,3,1);
    check(applyCourse(makeCourse(2)),"export seed");
    sched_setup();
    check(sched_activateDay(0),"seed activation");
    host::clock()=atDate(2028,3,1,4);
    sched_check();
    host::nvs().inject("get","last_fire",host::Action::ErrorBefore);
    reboot(); sched_check();
    check(courseSuspended && !audioCalls,"unknown watermark cannot replay");
    check(sched_activateDay(0),"restore watermark on activate");
    sched_check();
    check(!audioCalls,"no replay through activation");
    host::nvs().reboot(); reboot();
    std::string err,chunk;
    bool done=false;
    check(course_editor::beginExport(course_editor::kExportActive,err) &&
          course_editor::nextExportChunk(chunk,done,err),"export opened");
    check(course_editor::importCourseAuto(courseJsonV2(3),err),"overlap import");
    check(course_editor::nextExportChunk(chunk,done,err) && !done,"export survives independent draft");
    check(sched_courseApply(),"switch active");
    check(!course_editor::nextExportChunk(chunk,done,err) && !done,"stale stream cannot mix slots");
    check(course_editor::importCourseAuto(courseJsonV2(4),err),"new draft");
    course_store::CalendarState cal;
    check(readCalendar(cal) && !courseStore.applyDraft(courseGeneration,cal,err),"reject active instead of draft");
    std::string tab1,tab2,updated;
    check(courseStore.draftRevision(tab1,err),"first tab revision");
    const auto path="/course/g"+std::to_string(cal.draft_generation)+"/meta.json";
    const auto saved=host::files().at(path);
    host::files().erase(path);
    String status;
    check(sched_courseInfoJSON(status) && std::string(status.c_str()).find("\"draft_error\":true")!=std::string::npos,"active UI survives missing draft");
    host::files()[path]=saved;
    check(course_editor::importCourseAuto(courseJsonV2(5),err) && courseStore.draftRevision(tab2,err) && tab1!=tab2,"two tabs");
    check(!courseStore.matchesRevision(tab1,false) && courseStore.matchesRevision(tab2,false),"stale discard refused");
    check(!courseStore.matchesRevision(tab1,true) && courseStore.matchesRevision(tab2,true),"stale import refused");
    check(course_editor::clearDay(0,err) && courseStore.draftRevision(updated,err) && updated!=tab2,"same physical directory changed revision");
    host::nvs().reboot(); reboot();
    check(courseStore.draftRevision(tab2,err) && updated==tab2 && !courseRunning,"durable draft revision");
    check(sched_courseApply() && !courseStore.draftRevision(tab2,err),"no replay after apply");
    check(!courseStore.matchesRevision(updated,true),"old edit token invalid after apply");
    check(sched_activateDay(1) && !sched_courseApply() && courseRunning && activeDay==1,"no Apply on running ACTIVE");
}

static void test_review_recovery() {
    std::string err;
    freshEnvironment();
    host::clock()=atDate(2028,2,1);
    check(applyCourse(makeCourse(3)),"pending seed");
    sched_setup();
    check(sched_activateDay(0) && course_editor::importCourseAuto(courseJsonV2(2),err),"pending setup");
    gDeferCallback=true;
    host::clock()=atDate(2028,2,1,4);
    sched_check();
    check(gRelayPendingTag && deferred.active,"pending armed");
    bool cancelled=false;
    host::nvs().beforeOperation=[&](const std::string& op,const std::string& key){
        if (op=="set" && key=="course_state") cancelled=!gRelayPendingTag && !deferred.active;
    };
    check(sched_courseApply() && cancelled,"old pending tag cancelled before commit");
    host::nvs().beforeOperation=nullptr;
    for (bool published : {false,true}) {
        freshEnvironment();
        if (published) check(applyCourse(makeCourse(2)),"seed");
        host::nvs().inject("set",published?"course_state":"crs_boot",host::Action::VisibleAfterReboot);
        check(!course_editor::importCourseAuto(courseJsonV2(3),err) && !host::nvs().fault.armed,"set failed but flash changed");
        check(!courseStore.collect(err),"no cleanup on uncertain set");
        host::nvs().reboot(); reboot();
        course_editor::Info info;
        check(course_editor::info(info,err) && info.draftDirty && info.length==3,"keep hidden durable candidate");
    }
    for (bool meta : {false,true}) {
        freshEnvironment();
        check(course_editor::importCourseAuto(courseJsonV2(3),err),"bootstrap seed");
        const std::string base=meta?"/course/g1/meta":"/course/g1/d00";
        const auto original=host::files().at(base+".json");
        bool cut=false;
        host::fs().checkpoint=[&](){if (host::files().count(base+".bak")) throw host::PowerCut();};
        try {
            if (meta) course_editor::renameCourse("New",err);
            else course_editor::clearDay(0,err);
        } catch (const host::PowerCut&) { cut=true; }
        host::fs().checkpoint=nullptr;
        host::nvs().reboot(); reboot();
        check(cut && !courseMode && !courseRunning && host::files()[base+".json"]==original,"restore bootstrap file at boot");
    }
    freshEnvironment();
    check(applyCourse(makeCourse(2)),"legacy seed");
    uint32_t id;
    check(courseStore.cloneGeneration(1,id,err),"legacy clone");
    host::nvs().visible.erase("gong/crs_seq"); host::nvs().durable.erase("gong/crs_seq");
    host::files().erase("/course/g2/owner");
    host::files()["/course/owner.tmp"]="user";
    host::fs().checkpoint=[](){throw host::PowerCut();};
    try { reboot(); } catch (const host::PowerCut&) {}
    host::fs().checkpoint=nullptr;
    reboot();
    check(host::files()["/course/owner.tmp"]=="user","preserve foreign root file");
    check(course_editor::importCourseAuto(courseJsonV2(3),err) && host::files()["/course/owner.tmp"]=="user","no tmp collision on import");
    freshEnvironment();
    check(applyCourse(makeCourse(2)) && courseStore.cloneGeneration(1,id,err),"second legacy clone");
    host::files().erase("/course/g2/owner");
    host::fs().checkpoint=[](){throw host::PowerCut();};
    try { reboot(); } catch (const host::PowerCut&) {}
    host::fs().checkpoint=nullptr;
    reboot();
    check(!host::fs().dirs.count("/course/g2"),"legacy cleanup resumes after first write");
}

static void test_slot_migration() {
    for (int n : {31,32,33,100}) {
        freshEnvironment();
        host::clock()=atDate(2028,2,28);
        check(applyCourse(makeCourse(14)),"migration seed");
        sched_setup();
        check(sched_activateDay(6),"migration binding");
        host::clock()=atDate(2028,2,29,4);
        sched_check();
        check(audioCalls==1 && activeDay==7,"migration last gong");
        std::string err;
        check(course_editor::importCourseAuto(courseJsonV2(3),err),"migration draft");
        course_store::CalendarState cal;
        check(readCalendar(cal),"migration calendar");
        for (int i=0;i<n;++i) {
            uint32_t id;
            if (!courseStore.cloneGeneration(cal.draft_generation,id,err)) { check(false,"legacy clone"); return; }
            if (!i) cal.backup_generation=id;
            if (i%2) host::files().erase("/course/g"+std::to_string(id)+"/owner");
        }
        check(courseStore.saveCalendar(cal,err),"legacy v2");
        check(courseStore.generationCount()==n+2,"all old directories visible");
        LittleFS.mkdir("/course/g901");
        LittleFS.mkdir("/course/g902");
        host::files()["/course/g902/user.txt"]="untouched";
        host::files()["/course/pending_gen"]="1\n";
        for (int i=0;i<2;++i) {
            bool cut=false;
            host::fs().checkpoint=[&](){ throw host::PowerCut(); };
            try { reboot(); } catch (const host::PowerCut&) { cut=true; }
            host::fs().checkpoint=nullptr;
            check(cut,"cut inside migration cleanup");
            host::nvs().reboot();
        }
        reboot(); sched_check();
        check(courseRunning && activeDay==7 && courseCal.day_index==6 && courseCal.activation_date==20280228 &&
              courseLastFireValid && !audioCalls && !courseCal.backup_generation,"binding and watermark survive migration");
        check(host::fs().dirs.size()==4 && host::files().at("/course/g902/user.txt")=="untouched" &&
              !host::files().count("/course/pending_gen") && courseStore.validateGeneration(cal.draft_generation,3,err),"only active, draft and unrelated data");
        check(!courseStore.deleteGeneration(courseGeneration,err) && !courseStore.deleteGeneration(cal.draft_generation,err),"protected slots");
        host::fs().removeErrorPath="/course/g1/d00.json";
        check(sched_courseApply() && !courseRunning && courseStore.generationExists(1),"cleanup failure after commit");
        host::fs().removeErrorPath.clear();
        host::fs().failRmdir="/course/g1";
        reboot();
        check(host::fs().dirs.count("/course/g1"),"empty directory after rmdir fault");
        host::fs().failRmdir.clear();
        reboot();
        check(!host::fs().dirs.count("/course/g1") && courseGeneration==cal.draft_generation,"retry collection");
    }
}

static void test_special_cycle() {
    freshEnvironment();
    auto c=makeTemplateCourse(15,1,4);
    const char* names[]={"00","01","06","14"};
    for (int i=0;i<4;++i) {
        auto& ev=c.templates[names[i]]=c.templates.at("t"+std::to_string(i));
        ev[0].volume=30; ev[0].loop=1; ev[0].description=names[i];
        c.templates.erase("t"+std::to_string(i));
    }
    for (int i=0;i<15;++i) c.days[i].templateName=names[i==0?0:i==6?2:i==14?3:1];
    const auto start=atDate(2027,12,20,0);
    host::clock()=start;
    check(applyCompact(c),"four templates");
    sched_setup();
    check(sched_activateDay(0),"15 days");
    for (unsigned i=0;i<=45;++i) {
        host::clock()=start+86400*i+5*3600;
        host::ticks()+=86400000;
        sched_check(); sched_check();
        check(activeDay==int(i%15) && entries[0].description==c.days[i%15].templateName.c_str() &&
              audioCalls==i+1,"special day and one trigger");
    }
}

static void test_full_cycle() {
    freshEnvironment();
    const time_t start=atDate(2028,2,1,0,0);
    host::clock()=start;
    check(applyCourse(makeCourse(47)),"47 days");
    sched_setup();
    check(sched_activateDay(0),"activate leap year");
    for (int minute=0;minute<47*1440;++minute) {
        host::clock()=start+60*minute;
        host::ticks()+=60000;
        sched_check();
        sched_check();
        if (activeDay!=minute/1440 || audioCalls!=unsigned(minute/1440+(minute%1440>=240))) {
            check(false,"unexpected event/day in 47 day course"); return;
        }
    }
    check(audioCalls==47,"exactly 47 starts");
    host::clock()+=60;
    sched_check();
    check(activeDay==0 && audioCalls==47,"wrap without catchup");
    for (int i=0;i<100;++i) if (!sched_activateDay(i%47)) { check(false,"100 activations");return; }
    for (int i=0;i<1000;++i) {
        if (!sched_edit(1,5,i%60,String("stress"),1,1,true,10) || schedPendingSave) {
            check(false,"1000 edits"); return;
        }
    }
    check(count==1 && entries[0].minute==39,"last edit");
}

static void test_recovery_anchor() {
    freshEnvironment();
    host::clock()=atDate(2026,12,31,12,0);
    check(applyCourse(makeCourse(14)),"new year seed");
    sched_setup();
    check(sched_activateDay(0),"new year activate");
    courseSuspend("test");
    host::clock()=atDate(2027,1,2,12,0);
    reboot();
    check(activeDay==2 && audioCalls==0,"recover after two days without catchup");
    sched_check();
    check(activeDay==2,"do not advance twice after recovery");
    reboot();
    check(activeDay==2,"stable after second reboot");
    std::string base="/course/g"+std::to_string(courseGeneration)+"/d02";
    host::files()[base+".bak"]=host::files()[base+".json"];
    host::fs().failRead=true;
    host::fs().path=base+".json";
    std::string err;
    check(!courseStore.recover(err) && host::files().count(base+".bak"),"read failure must not replace file");
    host::fs().failRead=false;
    host::nvs().inject("open","gong",host::Action::ErrorBefore);
    course_store::CalendarState s;
    bool present;
    check(!courseStore.calendarStatus(s,present,err),"uncertain calendar is not empty");
}

static void test_review_guardrails() {
    freshEnvironment();
    host::clock()=atDate(2026,12,31,12,0);
    check(applyCourse(makeCourse(14)),"guard seed");
    sched_setup();
    check(sched_activateDay(0),"guard activate");
    check(!sched_courseRetry(),"retry must reject RUNNING");
    courseSuspend("test");
    check(sched_courseRetry() && courseRunning,"retry from suspended");
    std::string error;
    uint32_t orphan=0;
    check(courseStore.createGeneration(orphan,error),"unfinished candidate");
    const auto active=courseGeneration;
    host::files()["/course/g"+std::to_string(active)+"/d00.json"]="broken";
    reboot();
    check(courseSuspended,"broken course suspended");
    check(course_editor::importCourseAuto(courseJsonV2(2),error),"repair import despite deferred GC");
    check(courseStore.generationExists(active),"unreadable generation preserved during import");
    check(sched_courseApply() && !sched_isRunning(),"repaired course published but not activated");
}

static void test_apply_readback_guard() {
    freshEnvironment();
    host::clock()=atDate(2026,11,22,3,0);
    check(applyCourse(makeCourse(3)),"readback seed");
    sched_setup();
    check(sched_activateDay(0),"readback activate");
    const auto old=courseGeneration;
    check(sched_courseDraftClearDay(0),"replacement with empty day");
    bool armed=false;
    host::nvs().beforeOperation=[&](const std::string& op,const std::string& key) {
        if (!armed && op=="commit" && key=="course_state") {
            armed=true;
            host::nvs().inject("get","course_state",host::Action::ErrorBefore);
        }
    };
    check(!sched_courseApply() && armed && !host::nvs().fault.armed && courseSuspended,"calendar readback failure");
    host::nvs().beforeOperation=nullptr;
    course_store::CalendarState persisted;
    check(readCalendar(persisted) && persisted.active_generation!=old,"replacement durable");
    const auto filesBefore=host::files();
    check(!sched_editInDay(0,1,6,0,String("wrong"),1,1,true,10),"no stale PUT");
    check(!sched_addToDay(0,7,0,String("wrong"),1,1,10),"no stale POST");
    check(!sched_delFromDay(0,1) && filesBefore==host::files(),"no stale DELETE or file changes");
    check(!sched_courseRename(String("changed")),"failed publication blocks new edits");
    check(!sched_activateDay(0) && !courseRunning,"never play old generation under new calendar");
    check(!courseReloadCalendar() && courseCal.active_generation==old,"draft refresh cannot replace execution identity");
    host::nvs().reboot(); reboot();
    check(!courseRunning && courseGeneration==persisted.active_generation && sched_activateDay(0) && count==0,"new course on reboot");
}

static void test_first_import_gc() {
    freshEnvironment();
    host::files()["/day00.conf"]="[]";
    std::string err;
    for (int i=0;i<3;++i) {
        host::nvs().inject("commit","crs_boot",host::Action::CutBefore);
        // The public import wrapper converts exceptions to failure. Confirm
        // we hit the cut, then discard the volatile NVS view immediately.
        check(!course_editor::importCourseAuto(courseJsonV2(3),err) && !host::nvs().fault.armed &&
              courseStore.generationCount()==1,"bootstrap interrupted with owner");
        host::nvs().reboot(); reboot();
        check(courseStore.generationCount()==0 && host::files().at("/day00.conf")=="[]","bootstrap orphan reclaimed");
    }
    check(course_editor::importCourseAuto(courseJsonV2(3),err),"confirmed bootstrap");
    host::nvs().reboot(); reboot();
    course_editor::Info info;
    check(courseStore.generationCount()==1 && course_editor::info(info,err) && info.draftDirty && !info.hasCourse,"confirmed bootstrap protected");
    host::files()["/course/g"+std::to_string(info.draftGeneration)+"/meta.json"]="bad crc";
    String status;
    check(sched_courseInfoJSON(status) && std::string(status.c_str()).find("\"revision\":")!=std::string::npos &&
          std::string(status.c_str()).find("\"draft_error\":true")!=std::string::npos,"damaged bootstrap can be replaced with revision");
}

static void test_course_param() {
    uint32_t value=11;
    for (const char* input : {"", "abc", "1abc", " 0", "-1", "+1", "4294967296", "00000000000"})
        check(!course_http::decimal(input,strlen(input),value) && value==11,"reject malformed index or ID");
    check(course_http::decimal("00",2,value) && value==0,"explicit day zero");
    check(course_http::decimal("4294967295",10,value) && value==UINT32_MAX,"maximum ID");
}

static void test_corrupt_watermark() {
    for (bool restart : {false,true}) {
        freshEnvironment();
        host::clock()=atDate(2026,11,22,4,0);
        check(applyCourse(makeCourse(2)),"watermark seed");
        sched_setup();
        check(sched_activateDay(0),"start first course");
        sched_check();
        auto& nvs=host::nvs();
        auto& raw=nvs.durable.at("gong/last_fire").text;
        raw.back()=raw.back()=='0'?'1':'0';
        nvs.reboot(); reboot();
        check(courseSuspended && !sched_courseRetry() && !sched_activateDay(0),"corrupt bound watermark blocks replay");
        std::string err;
        check(course_editor::importCourseAuto(courseJsonV2(3),err) && sched_courseApply(),"replace damaged course");
        if (restart) { nvs.reboot(); reboot(); }
        check(!courseRunning && nvs.durable.count("gong/last_fire"),"no implicit activation or erasure");
        nvs.inject("erase","last_fire",host::Action::ErrorBefore);
        check(!sched_activateDay(1) && !nvs.fault.armed && !courseRunning,"repair failure stays stopped");
        check(sched_activateDay(1) && courseRunning && !nvs.durable.count("gong/last_fire"),"first explicit binding repairs bad CRC");
    }
}

static void test_retry_guards() {
    freshEnvironment();
    host::clock()=atDate(2026,11,22,3,0);
    check(applyCourse(makeCourse(3)),"retry seed");
    sched_setup();
    check(sched_activateDay(0),"retry activate");
    audioPlaying=true;
    check(sched_edit(1,5,0,String("new"),1,1,true,10) && schedPendingSave,"unsaved day");
    check(!sched_courseRename(String("clone")) && courseStore.generationCount()==1,"no stale clone");
    audioPlaying=false;
    sched_check();
    check(!schedPendingSave && sched_courseRename(String("fresh")),"clone after flush");
    host::nvs().inject("set","course_state",host::Action::VisibleAfterReboot);
    check(!sched_courseApply() && courseSuspended && !host::nvs().fault.armed,"uncertain publication");
    check(!sched_courseRetry() && !sched_isRunning(),"retry cannot bypass ambiguous NVS");
    host::nvs().reboot(); reboot();
    check(!sched_isRunning() && courseGeneration!=1,"reboot chooses durable APPLIED");

    freshEnvironment();
    host::clock()=atDate(2026,11,22,3,0);
    check(applyCourse(makeCourse(3)),"watermark seed");
    sched_setup();
    check(sched_activateDay(0),"watermark activate");
    commitFire(180,1,true,courseGeneration,0,20261122,host::clock());
    host::clock()=atDate(2026,11,22,4,0);
    host::nvs().inject("set","last_fire",host::Action::ErrorBefore);
    commitFire(240,2,true,courseGeneration,0,20261122,host::clock());
    check(!host::nvs().fault.armed && courseLastFire.minute==240,"RAM newer than NVS");
    courseSuspend("test");
    check(sched_courseRetry() && courseLastFire.minute==240,"retry preserves fresh RAM watermark");
}

static void test_calendar_race() {
    freshEnvironment();
    host::clock() = atDate(2026, 11, 22, 3, 0);
    check(applyCourse(makeCourse(14)), "seed");
    sched_setup();
    check(sched_activateDay(0), "activate");
    std::string err;
    bool interrupted=false;
    host::fs().checkpoint=[&](){
        if (!interrupted) { interrupted=true; courseSuspend("test"); }
    };
    check(course_editor::importCourseAuto(courseJsonV2(3),err),"import during suspend");
    host::fs().checkpoint=nullptr;
    course_store::CalendarState state;
    check(readCalendar(state) && (state.flags & course_store::kSuspended),"R01 keep suspension");
    host::nvs().inject("commit","course_state",host::Action::ErrorDurable);
    check(!sched_courseApply() && !courseApplyInProgress,"uncertain apply");
    check(!sched_isRunning(),"no stale calendar");
}

int main() {
    TestCase tests[] = {
        {"review_guardrails", test_review_guardrails},
        {"recovery_anchor", test_recovery_anchor},
        {"calendar_race", test_calendar_race},
        {"storage_interleaving", test_storage_interleaving},
        {"apply_readback_guard", test_apply_readback_guard},
        {"first_import_gc", test_first_import_gc},
        {"course_param", test_course_param},
        {"corrupt_watermark", test_corrupt_watermark},
        {"retry_guards", test_retry_guards},
        {"review_recovery", test_review_recovery},
        {"slot_migration", test_slot_migration},
        {"special_cycle", test_special_cycle},
        {"full_cycle", test_full_cycle},
        {"boundary_faults", test_boundary_faults},
        {"transaction_cuts", test_transaction_cuts},
        {"storage_faults", test_storage_faults},
        {"boot_applied_no_calls", test_boot_applied_no_calls},
        {"activate_day0_running", test_activate_day0_running},
        {"midnight_advance_day1", test_midnight_advance_day1},
        {"wrap_last_to_zero", test_wrap_last_to_zero},
        {"wrap_11_day_course", test_wrap_11_day_course},
        {"month_and_year_boundary", test_month_and_year_boundary},
        {"leap_day", test_leap_day},
        {"length_one_always_zero", test_length_one_always_zero},
        {"length_47_wrap", test_length_47_wrap},
        {"manual_activate_arbitrary", test_manual_activate_arbitrary},
        {"audio_defers_advance", test_audio_defers_advance},
        {"midnight_event_skipped_after_audio", test_midnight_event_skipped_after_audio},
        {"no_catchup_after_reboot", test_no_catchup_after_reboot},
        {"ordinary_edit_active_day", test_ordinary_edit_active_day},
        {"ordinary_edit_future_day", test_ordinary_edit_future_day},
        {"last_fire_suppresses_repeat", test_last_fire_suppresses_repeat},
        {"calendar_not_written_at_midnight", test_calendar_not_written_at_midnight},
        {"last_fire_separate_key", test_last_fire_separate_key},
        {"47_day_simulation", test_47_day_simulation},
        {"event_fires_at_time", test_event_fires_at_time},
        {"wrap_10_day_course", test_wrap_10_day_course},
        {"wrap_20_day_course", test_wrap_20_day_course},
        {"reboot_midcourse_keeps_day", test_reboot_midcourse_keeps_day},
        {"replace_course_different_length", test_replace_course_different_length},
        {"no_course_waits", test_no_course_waits},
        {"published_course_needs_manual_activation", test_published_course_needs_manual_activation},
        {"cow_scheduler_edits_reference_day", test_cow_scheduler_edits_reference_day},
        {"tpl_apply_activate_and_ring", test_tpl_apply_activate_and_ring},
        {"tpl_reboot_midnight_and_wrap", test_tpl_reboot_midnight_and_wrap},
        {"tpl_draft_browsing_keeps_running", test_tpl_draft_browsing_keeps_running},
        {"tpl_edit_draft_and_active_day", test_tpl_edit_draft_and_active_day},
        {"tpl_republish_other_length", test_tpl_republish_other_length},
        {"tpl_missing_templates_suspends", test_tpl_missing_templates_suspends},
        {"tpl_corrupt_templates_suspends", test_tpl_corrupt_templates_suspends},
        {"audit_corrupt_day_suspends", test_audit_corrupt_day_suspends},
        {"audit_midnight_broken_next_day", test_audit_midnight_broken_next_day},
        {"audit_length_one_and_47", test_audit_length_one_and_47},
        {"audit_import_during_running", test_audit_import_during_running},
        {"ms_to_next_lifecycle", test_msToNext_lifecycle},
        {"ms_to_next_disabled_suspended", test_msToNext_ignores_disabled_and_suspended_course},
        {"deferred_fire_commits", test_deferred_fire_commits_after_start},
        {"deferred_fire_cancelled", test_deferred_fire_cancelled_is_not_marked},
        {"deferred_fire_foreign_start", test_deferred_fire_not_credited_to_foreign_start},
        {"deferred_fire_survives_later_start", test_own_start_survives_a_later_foreign_start},
        {"prewarm_offsets_absolute", test_prewarm_offsets_at_absolute_time},
        {"prewarm_crosses_midnight", test_prewarm_crosses_midnight},
        {"prewarm_after_reboot", test_prewarm_target_survives_reboot},
        {"ms_to_next_wraps_last_day", test_ms_to_next_wraps_last_day},
        {"deferred_cancelled_by_edit", test_deferred_cancelled_by_event_edit},
    };
    for (const TestCase& t : tests) {
        const int before = failures;
        t.fn();
        std::cout << (failures == before ? "PASS " : "FAIL ") << t.name << "\n";
    }
    std::cout << "SUMMARY checks=" << checks << " failures=" << failures << "\n";
    return failures == 0 ? 0 : 1;
}
