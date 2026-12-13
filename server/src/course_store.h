// LittleFS course storage and NVS calendar state. Host-testable.
#pragma once

#include "course_model.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace course_store {

// Generation layouts.
//   kLayoutExpanded  — every day file carries its own event list (all courses
//                      published before stage A).
//   kLayoutTemplates — meta.json says "layout":"tpl1": the unique templates
//                      live once in templates.json and a day may be a
//                      reference {"template":"name"}.
enum : std::uint8_t {
    kLayoutExpanded = 0,
    kLayoutTemplates = 1,
};

// Test-only: called between building a template set and committing it, so the
// host regression test can simulate the other task committing first.
void setCacheCommitHook(void (*hook)());

// Longest template name accepted in templates.json.
const std::size_t kMaxTemplateNameBytes = 64;

// Calendar flags. A course may be published (APPLIED) without being bound to a
// calendar date. RUNNING means the activation date/day binding is valid.
enum CalendarFlag : std::uint8_t {
    kApplied = 0x01,
    kRunning = 0x02,
    kSuspended = 0x04,
    kEmergency = 0x08
};

struct CalendarState {
    std::uint32_t backup_generation = 0;  // legacy v2 only, retired at boot
    std::uint32_t active_generation;
    std::uint32_t draft_generation;
    std::uint32_t activation_date;  // YYYYMMDD, 0 when not activated
    std::uint8_t day_index;
    std::uint8_t course_length;
    std::uint8_t flags;
    std::uint8_t failure_count;

    CalendarState();
};

struct LastFire {
    std::uint32_t generation;
    std::uint8_t day_index;
    std::uint16_t minute;  // minute of day, 0..1439
    std::uint32_t event_id;
    std::uint32_t date;       // YYYYMMDD
    std::uint32_t timestamp;  // epoch seconds, used for clock-rollback checks

    LastFire();
};

struct CourseMeta {
    std::uint32_t generation;
    std::uint8_t course_length;
    std::string name;
    // kLayoutExpanded for every generation written before stage A. Only
    // kLayoutTemplates generations may contain day references and a
    // templates.json file.
    std::uint8_t layout;
    bool arrayDays = false;  // expanded v1: preserve bare arrays on export

    CourseMeta();
};

class CourseStore {
public:
    CourseStore();

    // Creates /course if needed. Does not touch existing generations.
    bool begin(std::string& error);

    bool hasCalendar();
    bool loadCalendar(CalendarState& out, std::string& error);
    bool saveCalendar(const CalendarState& state, std::string& error);
    bool publishGeneration(const CalendarState& prior, CalendarState& next, std::string& error);

    bool loadMeta(std::uint32_t generation, CourseMeta& out, std::string& error);
    bool loadDay(std::uint32_t generation, std::uint8_t day, course::Day& out,
                 std::string& error);

    // Atomic replacement of one day file. The supplied day must be materialised
    // (hasOwnEvents=true); templates are resolved by applyCourse before storage.
    bool saveDayAtomic(std::uint32_t generation, std::uint8_t day,
                       const course::Day& dayData, std::string& error);

    // Publishes a complete new generation. The generation is written and
    // validated first; NVS is updated last. The old generation remains usable
    // until the NVS write succeeds.
    bool applyCourse(const course::Course& course, std::uint32_t& newGeneration,
                     CalendarState& outState, std::string& error);

    // Stores a complete course as a draft generation. The active generation and
    // its calendar binding are not changed.
    bool saveDraftCourse(const course::Course& course,
                         std::uint32_t& draftGeneration,
                         CalendarState& outState, std::string& error);

    // Publishes an already validated draft generation. The active calendar
    // binding is replaced by APPLIED.
    bool applyDraft(std::uint32_t draftGeneration, CalendarState& outState,
                    std::string& error);

    // Copies every day of `from` into a brand-new generation and returns its
    // id. Days are copied one at a time, so only one day is held in RAM.
    enum class DayEdit { None, InsertEmpty, InsertCopy, Remove };
    bool cloneGeneration(std::uint32_t from, std::uint32_t& outGeneration,
                         std::string& error, DayEdit edit = DayEdit::None,
                         std::uint8_t index = 0);

    // Allocates an empty generation directory without writing meta.json. The
    // caller fills the days one at a time and publishes meta last with
    // saveMeta(), so an interrupted build leaves an unreferenced generation
    // rather than a mixed course.
    bool createGeneration(std::uint32_t& outGeneration, std::string& error);

    // Atomically replaces meta.json of an existing generation.
    bool saveMeta(const CourseMeta& meta, std::string& error);

    bool generationExists(std::uint32_t generation);

    bool validateGeneration(std::uint32_t generation, std::uint8_t expectedLength,
                            std::string& error, bool fresh = false);
    bool deleteGeneration(std::uint32_t generation, std::string& error);

    // Legacy marker only; its contents never authorize deletion.
    bool setPendingGeneration(std::uint32_t generation, std::string& error);
    bool reclaimPendingGeneration(std::string& error);

    // Bootstrap draft. Before the first Apply there is no calendar, so the
    // draft generation cannot be referenced from course_state. It is recorded
    // in its own NVS key instead; nothing executes from it and no calendar is
    // created until the operator applies the draft.
    bool draftRevision(std::string& revision, std::string& error, bool allowFirstEdit = false);
    bool writesBlocked() const;
    bool matchesRevision(const std::string& supplied, bool allowFirstEdit);
    bool advanceRevision(uint32_t generation, std::string& error);
    bool bootstrapStatus(std::uint32_t& id, std::string& error);
    std::uint32_t loadBootstrapGeneration();
    bool saveBootstrapGeneration(std::uint32_t generation, std::string& error);

    // Repairs interrupted file replacements and removes stale .tmp/.bak files.
    bool recover(std::string& error);
    bool collect(std::string& error);
private:
    bool sweep(std::string& error, uint32_t verified);
public:
    int generationCount();
    bool calendarStatus(CalendarState& state, bool& present, std::string& error);

    // ── Template set (stage A) ────────────────────────────────────────────
    // The unique templates of one generation, stored once in templates.json.
    // The cache is process-wide, strictly tagged with its generation and
    // fail-closed: a missing file, a CRC error, a broken body or an exhausted
    // budget leaves it empty, so loadDay() can never serve a partial schedule.
    static const std::size_t kMaxTemplates = 32;
    static const std::size_t kMaxTemplateEvents = 256;

    // Writes templates.json for `generation` atomically and invalidates the
    // cache. The caller sets meta.layout = kLayoutTemplates.
    bool writeTemplates(std::uint32_t generation,
                        const std::map<std::string, std::vector<course::Event> >& templates,
                        std::string& error);

    // ── Compact (template) generation writing — stage B ───────────────────
    // Writes one generation whose unique templates live once in templates.json
    // and whose days are references unless they carry individual events.
    // The generation is written and validated before anything references it.
    //
    // NOT part of the operational path: until stage E loads the template cache
    // at boot / Apply / Activate, the scheduler cannot execute such a
    // generation, so nothing here is called by the web handlers or the
    // scheduler. Compact storage is reachable from tests only.
    bool writeCompactGeneration(const course::Course& course,
                                std::uint32_t& outGeneration, std::string& error);
    bool applyCompactCourse(const course::Course& course,
                            std::uint32_t& newGeneration,
                            CalendarState& outState, std::string& error);
    // Streaming building blocks for a compact generation: the caller writes
    // templates, then the days one at a time, and finishes with meta.
    bool putDayReference(std::uint32_t generation, std::uint8_t day,
                         const std::string& templateName, std::string& error);
    bool finishCompactGeneration(std::uint32_t generation, std::uint8_t length,
                                 const std::string& name, std::string& error);

    bool saveCompactDraft(const course::Course& course,
                          std::uint32_t& draftGeneration,
                          CalendarState& outState, std::string& error);

    // A byte range of an existing buffer (no copy is made).
    struct RawPart {
        const char* data;
        std::size_t size;
    };

    // Writes templates.json by streaming already validated fragments, so an
    // import never builds the file in RAM. CRC is computed over the same
    // ranges in a first pass and the result is verified by re-reading.
    bool writeTemplatesParts(std::uint32_t generation, const RawPart* parts,
                             std::size_t count, std::string& error);

    // Loads the template set of `generation` into the cache. Returns true and
    // leaves the cache usable only on complete success. A different generation
    // always invalidates the previous entries first.
    bool prepareTemplates(std::uint32_t generation, std::string& error);
    // Loads into the *active* slot (boot / Apply / Activate). The active set is
    // never evicted by editor or validation work.
    bool prepareActiveTemplates(std::uint32_t generation, std::string& error);
    bool templatesReady(std::uint32_t generation) const;
    // Copies one template's events out under the cache lock. Callers never hold
    // a pointer into the cache, so a concurrent commit cannot invalidate it.
    bool lookupTemplate(std::uint32_t generation, const std::string& name,
                        std::vector<course::Event>& out, std::string& error) const;
    void invalidateTemplates();
    std::size_t cachedTemplateCount() const;
    std::size_t cachedTemplateEvents() const;
    std::uint32_t cachedTemplateGeneration() const;

    // ── Export helpers (stage D) ──────────────────────────────────────────
    // loadDayDescriptor() reads one day file without resolving a template
    // reference, so an export can tell "reference" from "own events" without
    // loading (or invalidating) the template cache.
    bool loadDayDescriptor(std::uint32_t generation, std::uint8_t day,
                           bool& isReference, std::string& templateName,
                           std::vector<course::Event>& events, std::string& error);

    // Streams templates.json one template per chunk. Independent of the cache;
    // a corrupt or missing file is reported instead of being half-exported.
    static void releaseExport();
    bool openTemplateExport(std::uint32_t generation, std::string& error);
    bool nextTemplateExportChunk(std::string& chunk, bool& done, std::string& error);
    // Names available in the opened template file (for reference validation).
    bool templateExportNames(std::vector<std::string>& out) const;

    bool lastFireStatus(LastFire& out, bool& present, std::string& error);
    bool loadLastFire(LastFire& out, std::string& error);
    bool saveLastFire(const LastFire& value, std::string& error);
    bool clearLastFire(std::string& error);

    static std::uint32_t crc32(const std::string& data);
};

}  // namespace course_store
