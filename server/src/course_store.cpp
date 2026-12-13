#include "course_store.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <nvs.h>
#include <atomic>
#ifdef ARDUINO
#include <sys/stat.h>
#include <dirent.h>
#endif

// The template cache is touched from two FreeRTOS tasks (see CacheGuard).
#if defined(ARDUINO)
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#endif

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace course_store {

// ── Template cache lock ─────────────────────────────────────────────────────
// Why this exists: the web handlers for import / apply / draft edits run with
// R_NOLOCK (their long LittleFS work happens outside sys_lock), while
// controlTask holds sys_lock and runs sched_check() -> courseLoadDay() on the
// same cache. On one core that still interleaves: a std::map mutated by
// loopTask while controlTask iterates it is a real race. This lock is a leaf
// mutex — nothing inside course_store takes sys_lock, so the only ordering is
// sys_lock -> cacheMutex and no cycle (hence no deadlock) is possible.
//
// It is never held during LittleFS I/O: a set is built in a local object and
// committed with a few map swaps, so the audio task is not blocked either.
#if defined(ARDUINO)
static StaticSemaphore_t s_cacheMutexBuffer;
static SemaphoreHandle_t s_cacheMutex = nullptr;
static portMUX_TYPE s_cacheMutexInit = portMUX_INITIALIZER_UNLOCKED;

static SemaphoreHandle_t cacheMutexHandle() {
    if (s_cacheMutex == nullptr) {
        portENTER_CRITICAL(&s_cacheMutexInit);
        if (s_cacheMutex == nullptr) {
            s_cacheMutex = xSemaphoreCreateMutexStatic(&s_cacheMutexBuffer);
        }
        portEXIT_CRITICAL(&s_cacheMutexInit);
    }
    return s_cacheMutex;
}

class CacheGuard {
public:
    CacheGuard() : handle_(cacheMutexHandle()) {
        if (handle_) xSemaphoreTake(handle_, portMAX_DELAY);
    }
    ~CacheGuard() {
        if (handle_) xSemaphoreGive(handle_);
    }
    CacheGuard(const CacheGuard&) = delete;
    CacheGuard& operator=(const CacheGuard&) = delete;

private:
    SemaphoreHandle_t handle_;
};
#else
// Host builds are single-threaded, but the guard is a real lock so the
// concurrency regression test exercises the same code path.
class CacheGuard {
public:
    CacheGuard() {
        while (flag_.test_and_set(std::memory_order_acquire)) {
        }
    }
    ~CacheGuard() { flag_.clear(std::memory_order_release); }
    CacheGuard(const CacheGuard&) = delete;
    CacheGuard& operator=(const CacheGuard&) = delete;

private:
    static std::atomic_flag flag_;
};

std::atomic_flag CacheGuard::flag_ = ATOMIC_FLAG_INIT;
#endif

namespace {

// Test-only hook: runs between building a set and committing it, so the host
// regression test can simulate the other task committing first.
void (*g_cacheCommitHook)() = nullptr;

// Defined below with the other cache helpers; declared here because
// deleteGeneration() uses it before its definition.
void invalidateTemplatesFor(std::uint32_t generation);

}  // namespace

void setCacheCommitHook(void (*hook)()) { g_cacheCommitHook = hook; }

namespace {

const char* kCourseDir = "/course";
const char* kNamespace = "gong";
const char* kCalendarKey = "course_state";
// NVS keys are limited to 15 characters (NVS_KEY_NAME_MAX_SIZE is 16 including
// the terminator); a longer key makes nvs_set_* fail with KEY_TOO_LONG on the
// device, which is why this one is short. See tests/host/nvs.h, which now
// enforces the same limit on the host.
const char* kBootstrapKey = "crs_boot";
const char* kLastFireKey = "last_fire";
const char* kMetaBase = "meta";

std::string toStd(const String& value) {
    return std::string(value.c_str(), value.length());
}

String toArduino(const std::string& value) {
    return String(value.c_str());
}

std::string hex32(std::uint32_t value) {
    char buffer[9];
    std::snprintf(buffer, sizeof(buffer), "%08lx",
                  static_cast<unsigned long>(value));
    return std::string(buffer);
}

bool parseU32(const std::string& text, std::uint32_t& out) {
    if (text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text.c_str(), &end, 10);
    if (errno == ERANGE || end == text.c_str() || *end != '\0') return false;
    if (value > 0xFFFFFFFFul) return false;
    out = static_cast<std::uint32_t>(value);
    return true;
}

bool parseHex32(const std::string& text, std::uint32_t& out) {
    if (text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text.c_str(), &end, 16);
    if (errno == ERANGE || end == text.c_str() || *end != '\0') return false;
    if (value > 0xFFFFFFFFul) return false;
    out = static_cast<std::uint32_t>(value);
    return true;
}

std::vector<std::string> splitSemicolon(const std::string& text) {
    std::vector<std::string> parts;
    std::string current;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == ';') {
            parts.push_back(current);
            current.clear();
        } else {
            current.push_back(text[i]);
        }
    }
    parts.push_back(current);
    return parts;
}

// Reads a file into `json` with a single allocation: the CRC header is parsed
// in place and erased from the same buffer, so a multi-KB templates.json is not
// copied twice on a device without PSRAM.
bool readFileWithCrc(const std::string& path, std::string& json,
                     std::string& error) {
    error.clear();
    File file = LittleFS.open(path.c_str(), "r");
    if (!file) {
        error = "cannot open " + path;
        return false;
    }
    std::string raw;
    const size_t length = file.size();
    // Bound allocation even for corrupt file metadata, before CRC parsing.
    if (length > 64 * 1024) { file.close(); error = "oversized course file"; return false; }
    raw.resize(length);
    size_t got = 0;
    if (length > 0) {
        got = file.readBytes(&raw[0], length);
        if (got != length) { file.close(); error="short read"; return false; }
        raw.resize(got);
    }
    file.close();

    const std::size_t newline = raw.find('\n');
    if (newline == std::string::npos) {
        error = "missing CRC header";
        return false;
    }
    std::string header = raw.substr(0, newline);
    if (!header.empty() && header[header.size() - 1] == '\r') {
        header.erase(header.size() - 1);
    }
    if (header.size() < 7 || header.compare(0, 6, "CRC32 ") != 0) {
        error = "invalid CRC header";
        return false;
    }
    std::uint32_t expected = 0;
    if (!parseHex32(header.substr(6), expected)) {
        error = "invalid CRC value";
        return false;
    }
    raw.erase(0, newline + 1);
    if (CourseStore::crc32(raw) != expected) {
        error = "CRC mismatch";
        return false;
    }
    json.swap(raw);
    return true;
}

// Incremental CRC so a file can be verified while it is streamed, without
// materialising it in RAM. Same polynomial and bit order as crc32().
std::uint32_t crc32Update(std::uint32_t crc, const void* data, std::size_t len) {
    const std::uint8_t* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask =
                static_cast<std::uint32_t>(-(static_cast<int>(crc & 1u)));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc;
}

const std::size_t kIoChunk = 256;

// Verifies a file's CRC header and content by streaming it: no copy of the file
// is created, which matters for a multi-KB templates.json on a device without
// PSRAM.
bool verifyFileStreamed(const std::string& path, std::uint32_t expected,
                        std::size_t expectedSize, std::string& error) {
    File check = LittleFS.open(path.c_str(), "r");
    if (!check) {
        error = "cannot re-open " + path;
        return false;
    }
    std::string line;
    for (;;) {
        const int c = check.read();
        if (c < 0) break;
        if (c == '\n') break;
        line.push_back(static_cast<char>(c));
    }
    std::uint32_t stored = 0;
    if (line.size() < 7 || line.compare(0, 6, "CRC32 ") != 0 ||
        !parseHex32(line.substr(6), stored)) {
        check.close();
        error = "verification failed for " + path;
        return false;
    }
    std::uint32_t crc = 0xFFFFFFFFu;
    std::size_t total = 0;
    char buffer[kIoChunk];
    for (;;) {
        const size_t got = check.readBytes(buffer, sizeof(buffer));
        if (got == 0) break;
        total += got;
        crc = crc32Update(crc, buffer, got);
    }
    check.close();
    if (~crc != stored || total != expectedSize || stored != expected) {
        error = "verification mismatch for " + path;
        return false;
    }
    return true;
}

// Streams `json` with a CRC header and verifies it by re-reading in chunks.
// No envelope string and no full read-back buffer: peak RAM is the caller's
// buffer plus one 256-byte chunk, which matters for a multi-KB templates file.
bool writeFileWithCrc(const std::string& path, const std::string& json,
                      std::string& error) {
    error.clear();
    File file = LittleFS.open(path.c_str(), "w");
    if (!file) {
        error = "cannot create " + path;
        return false;
    }
    const std::uint32_t expected = CourseStore::crc32(json);
    char header[24];
    const int headerLen = std::snprintf(header, sizeof(header), "CRC32 %08lx\n",
                                        static_cast<unsigned long>(expected));
    if (headerLen <= 0 ||
        file.write(reinterpret_cast<const uint8_t*>(header),
                   static_cast<std::size_t>(headerLen)) !=
            static_cast<std::size_t>(headerLen)) {
        file.close();
        LittleFS.remove(path.c_str());
        error = "short write to " + path;
        return false;
    }
    for (std::size_t offset = 0; offset < json.size(); offset += kIoChunk) {
        const std::size_t count =
            (json.size() - offset < kIoChunk) ? (json.size() - offset) : kIoChunk;
        if (file.write(reinterpret_cast<const uint8_t*>(json.data() + offset), count) !=
            count) {
            file.close();
            LittleFS.remove(path.c_str());
            error = "short write to " + path;
            return false;
        }
    }
    file.close();

    if (!verifyFileStreamed(path, expected, json.size(), error)) {
        LittleFS.remove(path.c_str());
        return false;
    }
    return true;
}

std::string generationDir(std::uint32_t generation) {
    return std::string(kCourseDir) + "/g" + std::to_string(generation);
}

std::string basePath(std::uint32_t generation, const std::string& name) {
    return generationDir(generation) + "/" + name;
}

std::string dayBase(std::uint32_t generation, std::uint8_t day) {
    char name[8];
    std::snprintf(name, sizeof(name), "d%02u", static_cast<unsigned>(day));
    return basePath(generation, name);
}

std::string metaBase(std::uint32_t generation) {
    return basePath(generation, kMetaBase);
}

std::string templateBase(std::uint32_t generation) {
    return basePath(generation, "templates");
}

std::string escapeText(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                    out += buffer;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

struct TemplateSlice {
    std::string name;
    std::size_t begin;
    std::size_t length;
    TemplateSlice() : begin(0), length(0) {}
};

// Reads templates.json into byte ranges: each template body is parsed on its
// own through the course model, so only one template is materialised in RAM at
// a time (a 32-event template costs the same peak as a 32-event day).
class TemplateScanner {
public:
    explicit TemplateScanner(const std::string& text) : text_(text), pos_(0) {}

    bool scan(std::vector<TemplateSlice>& out, std::string& error) {
        ws();
        if (!expect('{', error)) return false;
        bool sawFormat = false;
        bool sawVersion = false;
        bool sawTemplates = false;
        ws();
        if (peek() != '}') {
            for (;;) {
                std::string key;
                if (!readString(&key, 24, error)) return false;
                if (!expect(':', error)) return false;
                ws();
                if (key == "format") {
                    std::string value;
                    if (!readString(&value, 32, error)) return false;
                    if (value != "gong-course-templates") {
                        return fail(error, "unsupported templates format");
                    }
                    sawFormat = true;
                } else if (key == "version") {
                    std::string value;
                    if (!readNumber(value, error)) return false;
                    if (value != "1") return fail(error, "unsupported templates version");
                    sawVersion = true;
                } else if (key == "templates") {
                    if (!readTemplates(out, error)) return false;
                    sawTemplates = true;
                } else {
                    return fail(error, "unknown field: " + key);
                }
                ws();
                if (peek() == ',') {
                    ++pos_;
                    ws();
                    continue;
                }
                break;
            }
        }
        if (!expect('}', error)) return false;
        ws();
        if (pos_ != text_.size()) return fail(error, "trailing data");
        if (!sawFormat || !sawVersion || !sawTemplates) return fail(error, "missing fields");
        return true;
    }

private:
    const std::string& text_;
    std::size_t pos_;

    bool fail(std::string& error, const std::string& what) const {
        error = what + " at byte " + std::to_string(pos_);
        return false;
    }
    void ws() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }
    char peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }
    bool expect(char c, std::string& error) {
        ws();
        if (pos_ >= text_.size() || text_[pos_] != c) {
            return fail(error, std::string("expected '") + c + "'");
        }
        ++pos_;
        return true;
    }

    bool readString(std::string* out, std::size_t cap, std::string& error) {
        ws();
        if (peek() != '"') return fail(error, "expected a string");
        ++pos_;
        std::size_t written = 0;
        for (;;) {
            if (pos_ >= text_.size()) return fail(error, "unterminated string");
            const char c = text_[pos_++];
            if (c == '"') break;
            if (static_cast<unsigned char>(c) < 0x20) return fail(error, "control character in string");
            if (c != '\\') {
                if (out && written++ >= cap) return fail(error, "string too long");
                if (out) out->push_back(c);
                continue;
            }
            if (pos_ >= text_.size()) return fail(error, "truncated escape");
            const char esc = text_[pos_++];
            char decoded = esc;
            if (esc == 'u') {
                if (pos_ + 4 > text_.size()) return fail(error, "truncated \\u escape");
                unsigned code = 0;
                for (int i = 0; i < 4; ++i) {
                    const char h = text_[pos_++];
                    code <<= 4;
                    if (h >= '0' && h <= '9') code |= static_cast<unsigned>(h - '0');
                    else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned>(h - 'A' + 10);
                    else return fail(error, "invalid \\u escape");
                }
                // Names are ASCII in practice; encode the BMP code point as UTF-8.
                if (code < 0x80) {
                    decoded = static_cast<char>(code);
                    if (out && written++ >= cap) return fail(error, "string too long");
                    if (out) out->push_back(decoded);
                } else if (code < 0x800) {
                    if (out && written + 2 > cap) return fail(error, "string too long");
                    if (out) {
                        out->push_back(static_cast<char>(0xC0 | (code >> 6)));
                        out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        written += 2;
                    }
                } else {
                    if (out && written + 3 > cap) return fail(error, "string too long");
                    if (out) {
                        out->push_back(static_cast<char>(0xE0 | (code >> 12)));
                        out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                        out->push_back(static_cast<char>(0x80 | (code & 0x3F)));
                        written += 3;
                    }
                }
                continue;
            }
            if (esc == 'b') decoded = '\b';
            else if (esc == 'f') decoded = '\f';
            else if (esc == 'n') decoded = '\n';
            else if (esc == 'r') decoded = '\r';
            else if (esc == 't') decoded = '\t';
            else if (esc != '"' && esc != '\\' && esc != '/') return fail(error, "invalid escape");
            if (out && written++ >= cap) return fail(error, "string too long");
            if (out) out->push_back(decoded);
        }
        if (out == nullptr) return true;
        return true;
    }

    bool readNumber(std::string& out, std::string& error) {
        ws();
        out.clear();
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' ||
                c == 'e' || c == 'E') {
                out.push_back(c);
                ++pos_;
            } else {
                break;
            }
        }
        if (out.empty()) return fail(error, "expected a number");
        return true;
    }

    bool skipValue(int depth, std::string& error) {
        if (depth > 32) return fail(error, "nesting too deep");
        ws();
        const char c = peek();
        if (c == '"') return readString(nullptr, 0, error);
        if (c == '{' || c == '[') {
            const char open = c;
            const char close = (c == '{') ? '}' : ']';
            ++pos_;
            ws();
            if (peek() == close) {
                ++pos_;
                return true;
            }
            for (;;) {
                if (open == '{') {
                    if (!readString(nullptr, 0, error)) return false;
                    if (!expect(':', error)) return false;
                }
                if (!skipValue(depth + 1, error)) return false;
                ws();
                if (peek() == ',') {
                    ++pos_;
                    ws();
                    continue;
                }
                break;
            }
            return expect(close, error);
        }
        if (c == 't' || c == 'f' || c == 'n') {
            const char* literal = (c == 't') ? "true" : (c == 'f') ? "false" : "null";
            const std::size_t len = std::strlen(literal);
            if (pos_ + len > text_.size() || text_.compare(pos_, len, literal) != 0) {
                return fail(error, "invalid literal");
            }
            pos_ += len;
            return true;
        }
        std::string ignored;
        return readNumber(ignored, error);
    }

    bool readTemplates(std::vector<TemplateSlice>& out, std::string& error) {
        if (!expect('{', error)) return false;
        ws();
        if (peek() == '}') {
            ++pos_;
            return true;
        }
        for (;;) {
            TemplateSlice slice;
            if (!readString(&slice.name, kMaxTemplateNameBytes, error)) return false;
            if (slice.name.empty()) return fail(error, "template name must not be empty");
            if (!expect(':', error)) return false;
            ws();
            if (peek() != '[') return fail(error, "template body must be an array");
            slice.begin = pos_;
            if (!skipValue(1, error)) return false;
            slice.length = pos_ - slice.begin;
            if (out.size() >= CourseStore::kMaxTemplates) {
                return fail(error, "too many templates");
            }
            out.push_back(slice);
            ws();
            if (peek() == ',') {
                ++pos_;
                ws();
                continue;
            }
            break;
        }
        return expect('}', error);
    }
};

// One loaded template set, tagged with the generation it belongs to. `loaded`
// is only true after a complete successful load.
struct TemplateSet {
    std::uint32_t generation;
    bool loaded;
    std::size_t events;
    std::map<std::string, std::vector<course::Event> > items;

    TemplateSet() : generation(0), loaded(false), events(0) {}

    void clear() {
        generation = 0;
        loaded = false;
        events = 0;
        items.clear();
    }
};

// Two slots. The active slot belongs to the generation the scheduler is
// executing and is never evicted by editor/draft work; the draft slot serves
// every other generation (validation, browsing, editing a draft). This is what
// keeps a running schedule alive while the operator looks at another course.
struct TemplateCacheState {
    TemplateSet active;
    TemplateSet draft;
};

TemplateCacheState& templateCache() {
    static TemplateCacheState state;
    return state;
}

// Revision counters that close the "stale commit" window: a set is built
// outside the lock, so between reading the file and installing the result the
// generation may have been rewritten (writeTemplates) or deleted. Each mutation
// bumps the counter of its generation; `g_globalEpoch` covers a full clear.
// A commit is only allowed when both counters are unchanged since the load
// started, otherwise the freshly built set is discarded instead of being
// published with pre-write content.
std::uint32_t g_globalEpoch = 0;
// Only in-flight loads need a revision. Nodes live on their caller's stack;
// link/unlink and invalidation always run under CacheGuard.
struct CacheEpoch;
CacheEpoch* readers = nullptr;
struct CacheEpoch {
    uint32_t global = 0, id = 0;
    bool stale = false;
    CacheEpoch* next = nullptr;
    CacheEpoch() = default;
    CacheEpoch(const CacheEpoch&) = delete;
    void begin(uint32_t generation) {
        global = g_globalEpoch;
        id = generation;
        next = readers;
        readers = this;
    }
    ~CacheEpoch() {
        if (!id) return;
        CacheGuard guard;
        auto link = &readers;
        while (*link && *link != this) link = &(*link)->next;
        if (*link) *link = next;
    }
};

void noteGenerationMutation(uint32_t generation) {
    for (auto p=readers; p; p=p->next) if (p->id == generation) p->stale = true;
}

bool epochUnchanged(const CacheEpoch& epoch, uint32_t generation) {
    return epoch.id == generation && !epoch.stale && epoch.global == g_globalEpoch;
}

void clearTemplateCache() {
    templateCache().active.clear();
    templateCache().draft.clear();
}

// The set used by the cache accessors: the active one when present.
const TemplateSet* activeOrDraftSet() {
    const TemplateCacheState& cache = templateCache();
    if (cache.active.loaded) return &cache.active;
    if (cache.draft.loaded) return &cache.draft;
    return nullptr;
}

// The set belonging to `generation`, or null. Caller must hold a CacheGuard.
const TemplateSet* findTemplateSetLocked(std::uint32_t generation) {
    const TemplateCacheState& cache = templateCache();
    if (generation == 0) return nullptr;
    if (cache.active.loaded && cache.active.generation == generation) return &cache.active;
    if (cache.draft.loaded && cache.draft.generation == generation) return &cache.draft;
    return nullptr;
}

bool loadTemplateFile(std::uint32_t generation,
                      std::map<std::string, std::vector<course::Event> >& out,
                      std::size_t& totalEvents, std::string& error) {
    out.clear();
    totalEvents = 0;
    std::string raw;
    if (!readFileWithCrc(templateBase(generation) + ".json", raw, error)) return false;

    std::vector<TemplateSlice> slices;
    TemplateScanner scanner(raw);
    if (!scanner.scan(slices, error)) return false;

    std::map<std::string, std::vector<course::Event> > parsed;
    std::size_t events = 0;
    for (std::size_t i = 0; i < slices.size(); ++i) {
        const TemplateSlice& slice = slices[i];
        if (parsed.find(slice.name) != parsed.end()) {
            error = "duplicate template: " + slice.name;
            return false;
        }
        // Parse the body event by event: peak RAM is one event (~5 KB for a
        // 32-event template) instead of the ~82 KB the whole-array tree needs.
        std::vector<course::Event> parsedEvents;
        std::string parseError;
        if (!course::parseEventArrayBounded(raw.data() + slice.begin, slice.length,
                                            parsedEvents, parseError)) {
            error = "template " + slice.name + ": " + parseError;
            return false;
        }
        events += parsedEvents.size();
        if (events > CourseStore::kMaxTemplateEvents) {
            error = "too many template events";
            return false;
        }
        parsed[slice.name] = parsedEvents;
    }
    out.swap(parsed);
    totalEvents = events;
    return true;
}

bool templatesFilePresent(std::uint32_t generation) {
    const std::string base = templateBase(generation);
    return LittleFS.exists((base + ".json").c_str()) ||
           LittleFS.exists((base + ".tmp").c_str()) ||
           LittleFS.exists((base + ".bak").c_str());
}

// Never infer absence from an unsuccessful open.
enum class Path { Missing, File, Directory, Error };
Path probe(const std::string& path) {
#ifdef ARDUINO
    struct stat st;
    if (::stat(("/littlefs" + path).c_str(), &st) != 0)
        return errno == ENOENT ? Path::Missing : Path::Error;
    return S_ISDIR(st.st_mode) ? Path::Directory : Path::File;
#else
    if (host::fs().statError && (host::fs().statErrorPath.empty() || host::fs().statErrorPath == path)) return Path::Error;
    if (host::fs().dirs.count(path)) return Path::Directory;
    if (host::files().count(path)) return Path::File;
    auto it = host::files().lower_bound(path + "/");
    return it != host::files().end() && it->first.find(path + "/") == 0 ? Path::Directory : Path::Missing;
#endif
}

bool directory(const std::string& path) {
    const Path type = probe(path);
    return type == Path::Directory || (type == Path::Missing &&
        (LittleFS.mkdir(path.c_str()) || probe(path) == Path::Directory));
}

bool ensureGenerationDir(std::uint32_t generation) {
    return directory(kCourseDir) && directory(generationDir(generation));
}

bool unlinkKnown(const std::string& path, std::string& error) {
    const Path type = probe(path);
    if (type == Path::Missing || (type == Path::File && LittleFS.remove(path.c_str()))) return true;
    error = "cannot remove " + path;
    return false;
}

bool writeAtomic(const std::string& base, const std::string& json,
                 std::string& error) {
    const std::string path = base + ".json";
    const std::string tmp = base + ".tmp";
    const std::string bak = base + ".bak";

    if (!writeFileWithCrc(tmp, json, error)) return false;

    if (LittleFS.exists(path.c_str())) {
        if (LittleFS.exists(bak.c_str())) {
            if (!LittleFS.remove(bak.c_str())) {
                LittleFS.remove(tmp.c_str());
                error = "cannot remove old backup " + bak;
                return false;
            }
        }
        if (!LittleFS.rename(path.c_str(), bak.c_str())) {
            LittleFS.remove(tmp.c_str());
            error = "cannot back up " + path;
            return false;
        }
    }

    if (!LittleFS.rename(tmp.c_str(), path.c_str())) {
        if (LittleFS.exists(bak.c_str())) {
            LittleFS.rename(bak.c_str(), path.c_str());
        }
        error = "cannot publish " + path;
        return false;
    }
    LittleFS.remove(bak.c_str());
    return true;
}

bool recoverBase(const std::string& base, bool allowTmpRestore,
                 std::string& error) {
    const std::string path = base + ".json";
    const std::string tmp = base + ".tmp";
    const std::string bak = base + ".bak";

    std::string json;
    const Path type = probe(path);
    if (type == Path::Error || type == Path::Directory) { error="stat failed"; return false; }
    if (type == Path::File) {
        if (readFileWithCrc(path, json, error)) return true;
        // A transient I/O failure does not prove corruption.
        if (error == "short read" || error.find("cannot open ") == 0) return false;
        if (LittleFS.exists(bak.c_str())) {
            std::string backup;
            if (readFileWithCrc(bak, backup, error)) {
                if (!LittleFS.remove(path.c_str())) {
                    error = "cannot remove damaged " + path;
                    return false;
                }
                if (!LittleFS.rename(bak.c_str(), path.c_str())) {
                    error = "cannot restore " + bak;
                    return false;
                }
                LittleFS.remove(tmp.c_str());
                return true;
            }
        }
        if (allowTmpRestore && LittleFS.exists(tmp.c_str())) {
            std::string pending;
            if (readFileWithCrc(tmp, pending, error)) {
                if (!LittleFS.remove(path.c_str())) {
                    error = "cannot remove damaged " + path;
                    return false;
                }
                if (!LittleFS.rename(tmp.c_str(), path.c_str())) {
                    error = "cannot publish " + tmp;
                    return false;
                }
                return true;
            }
        }
        error = "damaged file without valid backup: " + path;
        return false;
    }

    if (LittleFS.exists(bak.c_str())) {
        std::string backup;
        if (readFileWithCrc(bak, backup, error)) {
            if (!LittleFS.rename(bak.c_str(), path.c_str())) {
                error = "cannot restore " + bak;
                return false;
            }
            LittleFS.remove(tmp.c_str());
            return true;
        }
    }

    if (allowTmpRestore && LittleFS.exists(tmp.c_str())) {
        std::string pending;
        if (readFileWithCrc(tmp, pending, error)) {
            if (!LittleFS.rename(tmp.c_str(), path.c_str())) {
                error = "cannot publish " + tmp;
                return false;
            }
            return true;
        }
    }

    error = "missing file: " + path;
    return false;
}

bool parseMetaJson(const std::string& json, CourseMeta& out, std::string& error) {
    DynamicJsonDocument doc(2048);
    const DeserializationError result = deserializeJson(doc, json);
    if (result) {
        error = "meta JSON parse error";
        return false;
    }
    if (doc.overflowed()) {
        error = "meta JSON too large";
        return false;
    }
    if (!doc["format"].is<const char*>() ||
        std::string(doc["format"].as<const char*>()) != "gong-course-store") {
        error = "invalid meta format";
        return false;
    }
    if (!doc["version"].is<std::uint32_t>() ||
        doc["version"].as<std::uint32_t>() != 1) {
        error = "invalid meta version";
        return false;
    }
    if (!doc["generation"].is<std::uint32_t>() ||
        !doc["course_length"].is<std::uint32_t>()) {
        error = "invalid meta fields";
        return false;
    }
    const std::uint32_t generation = doc["generation"].as<std::uint32_t>();
    const std::uint32_t length = doc["course_length"].as<std::uint32_t>();
    if (generation == 0 || length < 1 || length > course::kMaxDays) {
        error = "meta values out of range";
        return false;
    }
    if (!doc["name"].is<const char*>()) {
        error = "missing meta name";
        return false;
    }
    out.generation = generation;
    out.course_length = static_cast<std::uint8_t>(length);
    out.name = doc["name"].as<const char*>();
    out.arrayDays = doc["array_days"] | false;
    out.layout = kLayoutExpanded;
    if (doc.containsKey("layout")) {
        if (!doc["layout"].is<const char*>() ||
            std::string(doc["layout"].as<const char*>()) != "tpl1") {
            // An unknown layout would make day reference files unreadable, so
            // it is refused instead of being silently ignored.
            error = "unsupported generation layout";
            return false;
        }
        out.layout = kLayoutTemplates;
    }
    return true;
}

std::string makeMetaJson(const CourseMeta& meta, std::string& error) {
    DynamicJsonDocument doc(2048);
    doc["format"] = "gong-course-store";
    doc["version"] = 1;
    doc["generation"] = meta.generation;
    doc["course_length"] = meta.course_length;
    doc["name"] = meta.name;
    if (meta.layout == kLayoutTemplates) doc["layout"] = "tpl1";
    else if (meta.arrayDays) doc["array_days"] = true;
    if (doc.overflowed()) {
        error = "meta JSON too large";
        return std::string();
    }
    String output;
    serializeJson(doc, output);
    return toStd(output);
}

bool readCalendarBlob(const std::string& blob, CalendarState& out,
                      std::string& error) {
    const std::vector<std::string> parts = splitSemicolon(blob);
    if (parts.size() != 9 && parts.size() != 10) {
        error = "calendar field count mismatch";
        return false;
    }
    if (parts[0] != (parts.size() == 9 ? "v1" : "v2")) {
        error = "unsupported calendar version";
        return false;
    }
    std::uint32_t active = 0;
    std::uint32_t draft = 0;
    std::uint32_t date = 0;
    std::uint32_t day = 0;
    std::uint32_t length = 0;
    std::uint32_t flags = 0;
    std::uint32_t failures = 0;
    std::uint32_t expectedCrc = 0;
    if (!parseU32(parts[1], active) || !parseU32(parts[2], draft) ||
        !parseU32(parts[3], date) || !parseU32(parts[4], day) ||
        !parseU32(parts[5], length) || !parseU32(parts[6], flags) ||
        !parseU32(parts[7], failures) || !parseHex32(parts.back(), expectedCrc)) {
        error = "calendar numeric parse error";
        return false;
    }
    std::string payload;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        if (i) payload += ';';
        payload += parts[i];
    }
    if (CourseStore::crc32(payload) != expectedCrc) {
        error = "calendar CRC mismatch";
        return false;
    }
    if (day > 255 || length > 255 || flags > 255 || failures > 255) {
        error = "calendar value out of range";
        return false;
    }
    out.backup_generation = 0;
    if (parts.size() == 10 && !parseU32(parts[8], out.backup_generation)) {
        error = "invalid backup generation";
        return false;
    }
    out.active_generation = active;
    out.draft_generation = draft;
    out.activation_date = date;
    out.day_index = static_cast<std::uint8_t>(day);
    out.course_length = static_cast<std::uint8_t>(length);
    out.flags = static_cast<std::uint8_t>(flags);
    out.failure_count = static_cast<std::uint8_t>(failures);
    return true;
}

std::string makeCalendarBlob(const CalendarState& state) {
    std::string payload = state.backup_generation ? "v2;" : "v1;";
    payload += std::to_string(state.active_generation);
    payload += ';';
    payload += std::to_string(state.draft_generation);
    payload += ';';
    payload += std::to_string(state.activation_date);
    payload += ';';
    payload += std::to_string(static_cast<unsigned>(state.day_index));
    payload += ';';
    payload += std::to_string(static_cast<unsigned>(state.course_length));
    payload += ';';
    payload += std::to_string(static_cast<unsigned>(state.flags));
    payload += ';';
    payload += std::to_string(static_cast<unsigned>(state.failure_count));
    if (state.backup_generation) payload += ";" + std::to_string(state.backup_generation);
    return payload + ";" + hex32(CourseStore::crc32(payload));
}

bool readLastFireBlob(const std::string& blob, LastFire& out,
                      std::string& error) {
    const std::vector<std::string> parts = splitSemicolon(blob);
    if (parts.size() != 8) {
        error = "last_fire field count mismatch";
        return false;
    }
    if (parts[0] != "v1") {
        error = "unsupported last_fire version";
        return false;
    }
    std::uint32_t generation = 0;
    std::uint32_t day = 0;
    std::uint32_t minute = 0;
    std::uint32_t event = 0;
    std::uint32_t date = 0;
    std::uint32_t timestamp = 0;
    std::uint32_t expectedCrc = 0;
    if (!parseU32(parts[1], generation) || !parseU32(parts[2], day) ||
        !parseU32(parts[3], minute) || !parseU32(parts[4], event) ||
        !parseU32(parts[5], date) || !parseU32(parts[6], timestamp) ||
        !parseHex32(parts[7], expectedCrc)) {
        error = "last_fire numeric parse error";
        return false;
    }
    std::string payload;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        if (i) payload += ';';
        payload += parts[i];
    }
    if (CourseStore::crc32(payload) != expectedCrc) {
        error = "last_fire CRC mismatch";
        return false;
    }
    if (day > 255 || minute > 1439) {
        error = "last_fire value out of range";
        return false;
    }
    out.generation = generation;
    out.day_index = static_cast<std::uint8_t>(day);
    out.minute = static_cast<std::uint16_t>(minute);
    out.event_id = event;
    out.date = date;
    out.timestamp = timestamp;
    return true;
}

std::string makeLastFireBlob(const LastFire& value) {
    std::string payload = "v1;";
    payload += std::to_string(value.generation);
    payload += ';';
    payload += std::to_string(static_cast<unsigned>(value.day_index));
    payload += ';';
    payload += std::to_string(static_cast<unsigned>(value.minute));
    payload += ';';
    payload += std::to_string(value.event_id);
    payload += ';';
    payload += std::to_string(value.date);
    payload += ';';
    payload += std::to_string(value.timestamp);
    return payload + ";" + hex32(CourseStore::crc32(payload));
}

}  // namespace

CalendarState::CalendarState()
    : active_generation(0),
      draft_generation(0),
      activation_date(0),
      day_index(0),
      course_length(0),
      flags(0),
      failure_count(0) {}

LastFire::LastFire()
    : generation(0),
      day_index(0),
      minute(0),
      event_id(0),
      date(0),
      timestamp(0) {}

CourseMeta::CourseMeta()
    : generation(0), course_length(0), name(), layout(kLayoutExpanded) {}

const std::size_t CourseStore::kMaxTemplates;
const std::size_t CourseStore::kMaxTemplateEvents;

CourseStore::CourseStore() {}

std::uint32_t CourseStore::crc32(const std::string& data) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < data.size(); ++i) {
        crc ^= static_cast<std::uint8_t>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask =
                static_cast<std::uint32_t>(-(static_cast<int>(crc & 1u)));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

namespace {
bool readCalendarIfPresent(CalendarState& state, bool& present,
                           std::string& error) {
    present = false;
    error.clear();
    nvs_handle_t handle;
    esp_err_t rc = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (rc == ESP_ERR_NVS_NOT_FOUND) return true;
    if (rc != ESP_OK) { error = "cannot open NVS"; return false; }
    char raw[160];
    size_t size = sizeof(raw);
    rc = nvs_get_str(handle, kCalendarKey, raw, &size);
    nvs_close(handle);
    if (rc == ESP_ERR_NVS_NOT_FOUND) return true;
    if (rc != ESP_OK) { error = "calendar read failed"; return false; }
    present = true;
    return readCalendarBlob(raw, state, error);
}
}  // namespace

bool CourseStore::calendarStatus(CalendarState& state, bool& present, std::string& error) {
    return readCalendarIfPresent(state, present, error);
}

bool CourseStore::begin(std::string& error) {
    error.clear();
    if (directory(kCourseDir)) return true;
    error = "cannot create course directory";
    return false;
}

bool CourseStore::hasCalendar() {
    CalendarState state;
    bool present;
    std::string error;
    // Legacy yes/no callers must enter the checked load path on ambiguity.
    return !readCalendarIfPresent(state, present, error) || present;
}

namespace {
// After an ambiguous commit the in-process view need not match flash. Never
// reclaim or publish against that view. A cold start resolves the ambiguity.
#ifdef ARDUINO
std::atomic<bool> uncertain(false);
#else
bool& uncertain = host::nvs().uncertain;
#endif
bool readId(const char* key, uint32_t& id, std::string& error) {
    id = 0;
    nvs_handle_t h;
    esp_err_t rc = nvs_open(kNamespace, NVS_READONLY, &h);
    if (rc == ESP_OK) {
        rc = nvs_get_u32(h, key, &id);
        nvs_close(h);
    }
    if (rc == ESP_OK || rc == ESP_ERR_NVS_NOT_FOUND) return true;
    error = "Ошибка чтения NVS";
    return false;
}

bool writeId(const char* key, uint32_t id, std::string& error) {
    nvs_handle_t h;
    if (uncertain || nvs_open(kNamespace, NVS_READWRITE, &h) != ESP_OK) {
        error = "Запись NVS недоступна";
        return false;
    }
    esp_err_t rc = id ? nvs_set_u32(h,key,id) : nvs_erase_key(h,key);
    if (!id && rc == ESP_ERR_NVS_NOT_FOUND) rc = ESP_OK;
    if (rc == ESP_OK) {
        rc = nvs_commit(h);
        if (rc != ESP_OK) uncertain = true;
    } else if (rc != ESP_ERR_NVS_NOT_ENOUGH_SPACE) {
        // In particular ESP_ERR_NVS_REMOVE_FAILED may expose the new value
        // only after NVS re-initialization. Never trust a reread for GC.
        uncertain = true;
    }
    nvs_close(h);
    uint32_t actual;
    if (rc == ESP_OK && readId(key,actual,error) && actual == id) return true;
    if (rc == ESP_OK) uncertain = true;
    error = "Не подтверждена запись NVS";
    return false;
}
} // namespace

// Structural revisions use the directory id. In-place draft writes reserve
// a new sequence number *before* touching files, also invalidating stale tabs
// if a write fails or is interrupted. Reads never consume a sequence number.
bool CourseStore::advanceRevision(uint32_t generation, std::string& error) {
    uint32_t last;
    if (!readId("crs_seq",last,error)) return false;
    if (generation > last) last = generation;
    if (last == UINT32_MAX) { error = "Исчерпаны номера ревизий"; return false; }
    return writeId("crs_seq",last+1,error);
}

bool CourseStore::matchesRevision(const std::string& supplied, bool allowFirstEdit) {
    std::string actual, error;
    return !supplied.empty() && draftRevision(actual,error,allowFirstEdit) && supplied == actual;
}

bool CourseStore::draftRevision(std::string& revision, std::string& error, bool allowFirstEdit) {
    revision.clear();
    CalendarState cal;
    bool present;
    if (uncertain || !calendarStatus(cal,present,error)) return false;
    uint32_t id = cal.draft_generation, seq;
    if (!present && !bootstrapStatus(id,error)) return false;
    const bool first = !id || id == cal.active_generation;
    if ((first && !allowFirstEdit) || !readId("crs_seq",seq,error)) return false;
    revision = (first ? "a" + std::to_string(cal.active_generation) : std::to_string(id)) +
               "." + std::to_string(seq);
    return true;
}

bool CourseStore::bootstrapStatus(uint32_t& id, std::string& error) {
    error.clear();
    return readId(kBootstrapKey,id,error);
}

uint32_t CourseStore::loadBootstrapGeneration() {
    uint32_t id;
    std::string error;
    return bootstrapStatus(id,error) ? id : 0;
}

bool CourseStore::saveBootstrapGeneration(uint32_t id, std::string& error) {
    error.clear();
    return writeId(kBootstrapKey,id,error);
}

bool CourseStore::loadCalendar(CalendarState& out, std::string& error) {
    bool present;
    if (!readCalendarIfPresent(out,present,error)) return false;
    if (!present) error = "calendar not found";
    return present;
}

bool CourseStore::saveCalendar(const CalendarState& state, std::string& error) {
    error.clear();
    const auto blob = makeCalendarBlob(state);
    nvs_handle_t h;
    if (uncertain || nvs_open(kNamespace,NVS_READWRITE,&h) != ESP_OK) {
        error = "Запись календаря недоступна";
        return false;
    }
    esp_err_t rc = nvs_set_str(h,kCalendarKey,blob.c_str());
    if (rc == ESP_OK) {
        rc = nvs_commit(h);
        if (rc != ESP_OK) uncertain = true;
    } else if (rc != ESP_ERR_NVS_NOT_ENOUGH_SPACE) {
        // In particular ESP_ERR_NVS_REMOVE_FAILED may expose the new value
        // only after NVS re-initialization. Never trust a reread for GC.
        uncertain = true;
    }
    nvs_close(h);
    CalendarState actual;
    if (rc == ESP_OK) {
        // A successful commit with failed verification is not a rollback.
        // Keep writes/GC fenced even if constructing the readback throws.
        struct Verify {
            bool confirmed = false;
            ~Verify() { if (!confirmed) uncertain = true; }
        } verification;
        verification.confirmed = loadCalendar(actual,error) && makeCalendarBlob(actual) == blob;
        if (verification.confirmed) return true;
    }
    error = "Не подтверждена запись календаря";
    return false;
}

bool CourseStore::loadMeta(std::uint32_t generation, CourseMeta& out,
                           std::string& error) {
    error.clear();
    if (generation == 0) {
        error = "invalid generation";
        return false;
    }
    std::string json;
    if (!readFileWithCrc(metaBase(generation) + ".json", json, error)) {
        return false;
    }
    if (!parseMetaJson(json, out, error)) return false;
    if (out.generation != generation) {
        error = "meta generation mismatch";
        return false;
    }
    return true;
}

bool CourseStore::loadDay(std::uint32_t generation, std::uint8_t day,
                          course::Day& out, std::string& error) {
    error.clear();
    if (generation == 0 || day >= course::kMaxDays) {
        error = "day index out of range";
        return false;
    }
    std::string json;
    if (!readFileWithCrc(dayBase(generation, day) + ".json", json, error)) {
        return false;
    }
    // A reference day cannot be validated against an empty template map, so
    // the structural parse allows the unresolved name and loadDay() below
    // resolves it from the generation's own template set.
    course::Course one;
    if (!course::fromJsonUnresolved(json, one, error)) return false;
    if (one.generation != generation) {
        error = "day generation mismatch";
        return false;
    }
    if (one.days.size() != 1) {
        error = "day file must contain one day";
        return false;
    }
    course::Day resolved = one.days[0];
    if (!resolved.hasOwnEvents) {
        // A reference day: the events live once in templates.json. Without a
        // cache that belongs to this exact generation the day is unusable —
        // returning an empty day here would ring nothing while looking healthy.
        if (resolved.templateName.empty()) {
            error = "day has neither template nor events";
            return false;
        }
        // Copy the events while holding the cache lock: a pointer into the map
        // could be invalidated by the other task's commit.
        std::vector<course::Event> events;
        if (!lookupTemplate(generation, resolved.templateName, events, error)) {
            return false;
        }
        resolved.events.swap(events);
        resolved.hasOwnEvents = true;
        resolved.templateName.clear();
    }
    out = resolved;
    return true;
}

bool CourseStore::writesBlocked() const { return uncertain; }

bool CourseStore::saveDayAtomic(std::uint32_t generation, std::uint8_t day,
                                const course::Day& dayData,
                                std::string& error) {
    error.clear();
    if (writesBlocked()) { error = "Требуется перезапуск после ошибки NVS"; return false; }
    if (generation == 0 || day >= course::kMaxDays) {
        error = "day index out of range";
        return false;
    }
    if (!dayData.hasOwnEvents) {
        error = "day must be materialised before storage";
        return false;
    }
    course::Day stored = dayData;
    stored.templateName.clear();
    course::Course one;
    one.name = "day";
    one.generation = generation;
    one.days.push_back(stored);
    if (!course::validate(one, error)) return false;
    const std::string json = course::toJsonV2(one, true, error);
    if (json.empty()) return false;
    return writeAtomic(dayBase(generation, day), json, error);
}

bool CourseStore::publishGeneration(const CalendarState& prior, CalendarState& next,
                                    std::string& error) {
    CalendarState current;
    bool present;
    if (!calendarStatus(current,present,error)) return false;
    if (current.active_generation != prior.active_generation ||
        current.draft_generation != prior.draft_generation) {
        error = "Календарь изменился";
        return false;
    }
    next.backup_generation = 0;
    if (!saveCalendar(next,error)) return false;
    // The new slot was validated before commit. GC failure is not a rollback.
    try {
        std::string ignored;
        sweep(ignored,next.active_generation);
    } catch (const std::bad_alloc&) {
        // A subsequent boot/import retries from actual live references.
    }
    return true;
}

bool CourseStore::applyCourse(const course::Course& course,
                              std::uint32_t& newGeneration,
                              CalendarState& outState, std::string& error) {
    error.clear();
    if (!course::validate(course, error)) return false;
    if (course.days.empty() || course.days.size() > course::kMaxDays) {
        error = "course length out of range";
        return false;
    }

    CalendarState oldState;
    bool hasOld = false;
    if (!readCalendarIfPresent(oldState, hasOld, error)) return false;

    std::uint32_t generation = 0;
    if (!createGeneration(generation,error)) return false;

    for (std::size_t i = 0; i < course.days.size(); ++i) {
        std::vector<course::Event> events;
        if (!course::resolvedEvents(course, i, events, error)) return false;
        course::Day flat;
        flat.hasOwnEvents = true;
        flat.events = events;
        if (!saveDayAtomic(generation, static_cast<std::uint8_t>(i), flat,
                           error)) {
            return false;
        }
    }

    CourseMeta meta;
    meta.generation = generation;
    meta.course_length = static_cast<std::uint8_t>(course.days.size());
    meta.name = course.name;
    std::string metaJson = makeMetaJson(meta, error);
    if (metaJson.empty()) return false;
    if (!writeAtomic(metaBase(generation), metaJson, error)) return false;

    if (!validateGeneration(generation, meta.course_length, error)) return false;

    CalendarState next;
    next.active_generation = generation;
    next.draft_generation = generation;
    next.activation_date = 0;
    next.day_index = 0;
    next.course_length = meta.course_length;
    next.flags = kApplied;
    next.failure_count = 0;
    if (!publishGeneration(oldState, next, error)) return false;
    error.clear();
    newGeneration = generation;
    outState = next;
    return true;
}

bool CourseStore::saveDraftCourse(const course::Course& course,
                                  std::uint32_t& draftGeneration,
                                  CalendarState& outState,
                                  std::string& error) {
    error.clear();
    if (!course::validate(course, error)) return false;
    if (course.days.empty() || course.days.size() > course::kMaxDays) {
        error = "course length out of range";
        return false;
    }

    CalendarState oldState;
    bool hasOld = false;
    if (!readCalendarIfPresent(oldState, hasOld, error)) return false;

    std::uint32_t generation = 0;
    if (!createGeneration(generation,error)) return false;

    for (std::size_t i = 0; i < course.days.size(); ++i) {
        std::vector<course::Event> events;
        if (!course::resolvedEvents(course, i, events, error)) return false;
        course::Day flat;
        flat.hasOwnEvents = true;
        flat.events = events;
        if (!saveDayAtomic(generation, static_cast<std::uint8_t>(i), flat,
                           error)) {
            return false;
        }
    }

    CourseMeta meta;
    meta.generation = generation;
    meta.course_length = static_cast<std::uint8_t>(course.days.size());
    meta.name = course.name;
    std::string metaJson = makeMetaJson(meta, error);
    if (metaJson.empty()) return false;
    if (!writeAtomic(metaBase(generation), metaJson, error)) return false;
    if (!validateGeneration(generation, meta.course_length, error)) return false;

    CalendarState next = oldState;
    next.draft_generation = generation;
    if (!hasOld) {
        next.active_generation = 0;
        next.activation_date = 0;
        next.day_index = 0;
        next.course_length = meta.course_length;
        next.flags = 0;
        next.failure_count = 0;
    }
    if (!saveCalendar(next, error)) return false;

    if (hasOld && oldState.draft_generation > 0 &&
        oldState.draft_generation != generation &&
        oldState.draft_generation != oldState.active_generation) {
        deleteGeneration(oldState.draft_generation, error);
    }
    error.clear();
    draftGeneration = generation;
    outState = next;
    return true;
}

bool CourseStore::applyDraft(std::uint32_t draftGeneration,
                             CalendarState& outState, std::string& error) {
    error.clear();
    if (draftGeneration == 0) {
        error = "invalid draft generation";
        return false;
    }
    CourseMeta meta;
    if (!loadMeta(draftGeneration, meta, error)) return false;
    if (!validateGeneration(draftGeneration, meta.course_length, error, true)) {
        return false;
    }

    CalendarState oldState;
    bool hasOld = false;
    if (!readCalendarIfPresent(oldState, hasOld, error)) return false;

    uint32_t bootstrap = 0;
    if (!hasOld && !bootstrapStatus(bootstrap,error)) return false;
    if ((hasOld ? oldState.draft_generation : bootstrap) != draftGeneration ||
        oldState.active_generation == draftGeneration) {
        error = "Черновик изменён";
        return false;
    }
    CalendarState next;
    next.active_generation = draftGeneration;
    next.draft_generation = draftGeneration;
    next.activation_date = 0;
    next.day_index = 0;
    next.course_length = meta.course_length;
    next.flags = kApplied;
    next.failure_count = 0;
    if (!publishGeneration(oldState, next, error)) return false;
    error.clear();
    outState = next;
    return true;
}

bool CourseStore::cloneGeneration(std::uint32_t from,
                                  std::uint32_t& outGeneration,
                                  std::string& error, DayEdit edit, std::uint8_t index) {
    error.clear();
    if (from == 0) {
        error = "invalid generation";
        return false;
    }
    CourseMeta meta;
    if (!loadMeta(from, meta, error)) return false;
    if (meta.course_length == 0 || meta.course_length > course::kMaxDays) {
        error = "generation length out of range";
        return false;
    }

    const bool inserting = edit == DayEdit::InsertEmpty || edit == DayEdit::InsertCopy;
    const bool removing = edit == DayEdit::Remove;
    if ((edit == DayEdit::InsertCopy && index >= meta.course_length) ||
        (inserting && (index > meta.course_length || meta.course_length == course::kMaxDays)) ||
        (removing && (index >= meta.course_length || meta.course_length == 1))) {
        error = "Недопустимое изменение длины курса";
        return false;
    }
    const uint8_t length = meta.course_length + inserting - removing;
    uint32_t generation = 0;
    if (!createGeneration(generation,error)) return false;
    std::string ignored;
    if (meta.layout == kLayoutTemplates) {
        std::string templates;
        if (!readFileWithCrc(templateBase(from) + ".json",templates,error) ||
            !writeAtomic(templateBase(generation),templates,error)) {
            deleteGeneration(generation,ignored);
            return false;
        }
    }
    // Remap descriptors, not resolved days. Repeated templates stay shared.
    for (uint8_t target = 0; target < length; ++target) {
        course::Day data;
        data.hasOwnEvents = true;
        bool reference = false;
        const bool empty = edit == DayEdit::InsertEmpty && target == index;
        if (!empty) {
            uint8_t source = target;
            if (removing && target >= index) ++source;
            if (inserting && target > index) --source;
            if (!loadDayDescriptor(from,source,reference,data.templateName,data.events,error)) {
                deleteGeneration(generation,ignored);
                return false;
            }
        }
        const bool written = reference ? putDayReference(generation,target,data.templateName,error)
                                       : saveDayAtomic(generation,target,data,error);
        if (!written) {
            deleteGeneration(generation,ignored);
            return false;
        }
    }
    meta.generation = generation;
    meta.course_length = length;
    if (!saveMeta(meta,error) || !validateGeneration(generation,length,error)) {
        deleteGeneration(generation,ignored);
        return false;
    }
    error.clear();
    outGeneration = generation;
    return true;
}

bool CourseStore::createGeneration(std::uint32_t& outGeneration,
                                   std::string& error) {
    error.clear();
    CalendarState state;
    bool present;
    uint32_t last, boot;
    if (!calendarStatus(state,present,error) || !bootstrapStatus(boot,error) ||
        !readId("crs_seq",last,error)) return false;
    for (auto id : {state.active_generation,state.draft_generation,state.backup_generation,boot})
        if (id > last) last = id;
    uint32_t generation = last + 1;
    const size_t total = LittleFS.totalBytes(), used = LittleFS.usedBytes();
    if (used >= total || total - used < 8192) {
        error = "not enough space in LittleFS";
        return false;
    }
    while (generation) {
        const Path entry = probe(generationDir(generation));
        if (entry == Path::Error) { error="generation stat failed"; return false; }
        if (entry == Path::Missing && generation != state.backup_generation &&
            generation != state.active_generation && generation != state.draft_generation) break;
        ++generation;
    }
    if (!generation) { error = "Исчерпаны номера ревизий"; return false; }
    if (!writeId("crs_seq",generation,error)) return false;
    if (!ensureGenerationDir(generation)) {
        error = "cannot create generation directory";
        return false;
    }
    // Write only inside the directory just allocated. One small write; no
    // shared scratch path which could collide with a pre-upgrade user file.
    const auto owner = basePath(generation,"owner");
    const auto payload = "gong:" + std::to_string(generation);
    const auto marker = "CRC32 " + hex32(crc32(payload)) + "\n" + payload;
    File file = LittleFS.open(owner.c_str(),"w");
    const bool written = file && file.write(reinterpret_cast<const uint8_t*>(marker.data()),
                                            marker.size()) == marker.size();
    file.close();
    std::string actual;
    if (!written || !readFileWithCrc(owner,actual,error) || actual != payload) {
        error = "Не удалось записать маркер курса";
        LittleFS.remove(owner.c_str());
        LittleFS.rmdir(generationDir(generation).c_str());
        return false;
    }
    outGeneration = generation;
    return true;
}

bool CourseStore::saveMeta(const CourseMeta& meta, std::string& error) {
    error.clear();
    if (meta.generation == 0) {
        error = "invalid generation";
        return false;
    }
    if (meta.course_length == 0 || meta.course_length > course::kMaxDays) {
        error = "course length out of range";
        return false;
    }
    const std::string json = makeMetaJson(meta, error);
    if (json.empty()) return false;
    return writeAtomic(metaBase(meta.generation), json, error);
}

bool CourseStore::generationExists(std::uint32_t generation) {
    if (generation == 0) return false;
    return LittleFS.exists((metaBase(generation) + ".json").c_str());
}

bool CourseStore::validateGeneration(std::uint32_t generation,
                                     std::uint8_t expectedLength,
                                     std::string& error, bool fresh) {
    error.clear();
    CourseMeta meta;
    if (!loadMeta(generation, meta, error)) return false;
    if (meta.course_length != expectedLength) {
        error = "course length mismatch";
        return false;
    }
    if (meta.layout == kLayoutTemplates) {
        // A cached set is not evidence that the published bytes still exist.
        if (fresh) invalidateTemplatesFor(generation);
        if (!prepareTemplates(generation,error)) return false;
    }
    for (std::uint8_t i = 0; i < meta.course_length; ++i) {
        course::Day day;
        if (!loadDay(generation, i, day, error)) return false;
    }
    return true;
}

namespace {
bool references(CalendarState& state, uint32_t& boot, std::string& error) {
    bool present;
    if (uncertain) { error = "Требуется перезапуск после ошибки NVS"; return false; }
    return readCalendarIfPresent(state,present,error) && readId(kBootstrapKey,boot,error);
}

bool live(const CalendarState& s, uint32_t boot, uint32_t id) {
    return id == boot || id == s.active_generation || id == s.draft_generation || id == s.backup_generation;
}

// Cursor, not an inventory: close the directory before mutating it. Keep
// just the next candidate in numeric order, regardless of legacy volume.
struct Scan {
    uint32_t after, next = 0;
    int count = 0;
    explicit Scan(uint32_t cursor = 0) : after(cursor) {}
    void visit(const std::string& name) {
        uint32_t id;
        if (name.empty() || name[0]!='g' || !parseU32(name.substr(1),id) ||
            !id || name != "g" + std::to_string(id)) return;
        ++count;
        if (id > after && (!next || id < next)) next = id;
    }
    bool scan() {
#ifdef ARDUINO
        DIR* root = opendir("/littlefs/course");
        if (!root) return errno == ENOENT;
        struct Close { DIR* dir; ~Close() { closedir(dir); } } close{root};
        for (;;) {
            errno = 0;
            dirent* entry = readdir(root);
            if (!entry) return !errno;
            if (entry->d_type == DT_DIR) visit(entry->d_name);
        }
#else
        for (const auto& dir : host::fs().dirs)
            if (!dir.compare(0,8,"/course/")) visit(dir.substr(8));
        return true;
#endif
    }
};
} // namespace

int CourseStore::generationCount() {
    Scan all;
    return all.scan() ? all.count : -1;
}

bool CourseStore::collect(std::string& error) {
    return sweep(error,0);
}

bool CourseStore::sweep(std::string& error, uint32_t verified) {
    CalendarState state;
    uint32_t boot;
    if (!references(state,boot,error)) return false;
    if (!reclaimPendingGeneration(error)) return false;
    const uint32_t current = state.active_generation ? state.active_generation : boot;
    bool validated = current && current == verified;
    uint32_t cursor = 0;
    for (;;) {
        Scan scan(cursor);
        if (!scan.scan()) { error = "Ошибка обхода LittleFS"; return false; }
        const uint32_t id = scan.next;
        if (!id) return true;
        cursor = id;
        if (live(state,boot,id)) continue;
        const auto path = basePath(id,"owner");
        std::string marker, ignored;
        CourseMeta meta;
        const auto type = probe(path);
        const bool legacy = type == Path::Missing;
        if (legacy && !loadMeta(id,meta,ignored)) {
            // rmdir cannot remove a nonempty directory. Never recurse.
            LittleFS.rmdir(generationDir(id).c_str());
            continue;
        }
        if (!legacy && (type != Path::File || !readFileWithCrc(path,marker,ignored) ||
                        marker != "gong:" + std::to_string(id))) continue;
        // Before first publication only our CRC owner proves a private
        // staging directory. Preserve unreferenced legacy courses for repair.
        if (!current && legacy) continue;
        if (current && !validated) {
            if (!loadMeta(current,meta,ignored) ||
                (state.active_generation && meta.course_length != state.course_length) ||
                !validateGeneration(current,meta.course_length,ignored)) return true;
            validated = true;
        }
        // Legacy meta.json is proof of ownership. Remove it last rather
        // than manufacturing a new marker (also works on a full volume).
        if (!deleteGeneration(id,error)) return false;
#ifdef ARDUINO
        delay(1);
#endif
    }
}

bool CourseStore::deleteGeneration(std::uint32_t generation, std::string& error) {
    error.clear();
    if (!generation) return true;
    CalendarState state;
    uint32_t boot;
    if (!references(state,boot,error)) return false;
    if (live(state,boot,generation)) { error = "protected generation"; return false; }
    for (unsigned i=0; i<course::kMaxDays+2; ++i) {
        const auto base = i < course::kMaxDays ? dayBase(generation,i) :
            (i == course::kMaxDays ? templateBase(generation) : metaBase(generation));
        for (const char* ext : {".tmp", ".bak", ".json"})
            if (!unlinkKnown(base+ext,error)) return false;
    }
    if (!unlinkKnown(basePath(generation,"owner"),error)) return false;
    const auto dir = generationDir(generation);
    if (probe(dir)!=Path::Missing && !LittleFS.rmdir(dir.c_str())) {
        error = "cannot remove " + dir;
        return false;
    }
    invalidateTemplatesFor(generation);
    return true;
}

bool CourseStore::setPendingGeneration(std::uint32_t generation,
                                       std::string& error) {
    error.clear();
    const std::string path = std::string(kCourseDir) + "/pending_gen";
    if (generation == 0) {
        LittleFS.remove(path.c_str());
        return true;
    }
    File file = LittleFS.open(path.c_str(), "w");
    if (!file) {
        error = "cannot write pending generation";
        return false;
    }
    const std::string text = std::to_string(generation) + "\n";
    const size_t written = file.write(
        reinterpret_cast<const uint8_t*>(text.data()), text.size());
    file.close();
    if (written != text.size()) {
        LittleFS.remove(path.c_str());
        error = "short write to pending generation";
        return false;
    }
    return true;
}

bool CourseStore::reclaimPendingGeneration(std::string& error) {
    // Legacy, unauthenticated number: never use as authority for deletion.
    error.clear();
    const std::string path = std::string(kCourseDir) + "/pending_gen";
    if (probe(path) == Path::Missing) return true;
    // Removing the obsolete marker itself cannot authorize deleting data.
    return unlinkKnown(path,error);
}

bool CourseStore::recover(std::string& error) {
    error.clear();
    // Retry can resume a previously RUNNING record without any NVS write.
    // After an ambiguous publication only a reboot can resolve that record.
    if (uncertain) { error = "Требуется перезапуск после ошибки NVS"; return false; }
    CalendarState state;
    bool present = false;
    if (!readCalendarIfPresent(state, present, error)) return false;
    if (!present) {
        uint32_t boot;
        if (!bootstrapStatus(boot,error)) return false;
        if (!boot) return true;
        // Bootstrap has no calendar yet. Restore meta first to discover the
        // bounded day count; reuse the exact same file recovery as ACTIVE.
        CourseMeta meta;
        if (!recoverBase(metaBase(boot),false,error) || !loadMeta(boot,meta,error)) return false;
        state.active_generation = boot;
        state.course_length = meta.course_length;
    }
    if (state.active_generation == 0 || state.course_length == 0) {
        error = "calendar has no active generation";
        return false;
    }
    if (!recoverBase(metaBase(state.active_generation), false, error)) {
        return false;
    }
    // A template generation cannot be validated before templates.json is
    // repaired, so it is restored right after meta (same tmp/bak rules).
    if (templatesFilePresent(state.active_generation) &&
        !recoverBase(templateBase(state.active_generation), true, error)) {
        return false;
    }
    for (std::uint8_t i = 0; i < state.course_length; ++i) {
        if (!recoverBase(dayBase(state.active_generation, i), true, error)) {
            return false;
        }
    }
    if (state.draft_generation != 0 &&
        state.draft_generation != state.active_generation) {
        // Draft recovery is best-effort: a broken draft must not stop the
        // active course from running.
        std::string ignored;
        recoverBase(metaBase(state.draft_generation), false, ignored);
        if (templatesFilePresent(state.draft_generation)) {
            recoverBase(templateBase(state.draft_generation), true, ignored);
        }
        CourseMeta draft;
        if (loadMeta(state.draft_generation, draft, ignored)) {
            for (std::uint8_t i = 0; i < draft.course_length; ++i)
                recoverBase(dayBase(state.draft_generation, i), true, ignored);
        }
    }
    // Recovery touched the files on disk; never keep a set loaded before it.
    invalidateTemplates();
    return validateGeneration(state.active_generation, state.course_length,
                              error);
}

namespace {

// Replaces writeFileWithCrc() for content that only exists as byte ranges in a
// caller-owned buffer (the import stream). The CRC is computed in a first pass
// over the same ranges, so nothing proportional to the file is allocated.
bool writePartsStreamed(const std::string& base, const CourseStore::RawPart* parts,
                        std::size_t count, std::string& error) {
    const std::string path = base + ".json";
    const std::string tmp = base + ".tmp";
    const std::string bak = base + ".bak";

    std::uint32_t crc = 0xFFFFFFFFu;
    std::size_t total = 0;
    for (std::size_t i = 0; i < count; ++i) {
        crc = crc32Update(crc, parts[i].data, parts[i].size);
        total += parts[i].size;
    }
    const std::uint32_t stored = ~crc;

    File file = LittleFS.open(tmp.c_str(), "w");
    if (!file) {
        error = "cannot create " + tmp;
        return false;
    }
    char header[24];
    const int headerLen = std::snprintf(header, sizeof(header), "CRC32 %08lx\n",
                                        static_cast<unsigned long>(stored));
    bool ok = headerLen > 0 &&
              file.write(reinterpret_cast<const uint8_t*>(header),
                         static_cast<std::size_t>(headerLen)) ==
                  static_cast<std::size_t>(headerLen);
    for (std::size_t i = 0; ok && i < count; ++i) {
        ok = file.write(reinterpret_cast<const uint8_t*>(parts[i].data), parts[i].size) ==
             parts[i].size;
    }
    file.close();
    if (!ok) {
        LittleFS.remove(tmp.c_str());
        error = "short write to " + tmp;
        return false;
    }

    if (!verifyFileStreamed(tmp, stored, total, error)) return false;
    if (LittleFS.exists(path.c_str())) {
        if (!unlinkKnown(bak,error)) return false;
        if (!LittleFS.rename(path.c_str(), bak.c_str())) {
            LittleFS.remove(tmp.c_str());
            error = "cannot back up " + path;
            return false;
        }
    }
    if (!LittleFS.rename(tmp.c_str(), path.c_str())) {
        if (LittleFS.exists(bak.c_str())) LittleFS.rename(bak.c_str(), path.c_str());
        error = "cannot publish " + path;
        return false;
    }
    if (!verifyFileStreamed(path, stored, total, error)) return false;
    return unlinkKnown(bak,error);
}

}  // namespace

namespace {

// Writing (or deleting) one generation must only drop *its* cached set. The
// active slot may belong to another generation that is currently running: an
// import of a new draft must not force the running course to reload its
// templates at the next midnight tick.
void invalidateTemplatesFor(std::uint32_t generation) {
    if (generation == 0) return;
    CacheGuard guard;
    // Mark the generation as mutated *before* dropping the entries: a load
    // that started earlier must not re-publish what it read before the write.
    noteGenerationMutation(generation);
    if (templateCache().active.generation == generation) templateCache().active.clear();
    if (templateCache().draft.generation == generation) templateCache().draft.clear();
}

}  // namespace

bool CourseStore::writeTemplatesParts(std::uint32_t generation, const RawPart* parts,
                                      std::size_t count, std::string& error) {
    error.clear();
    if (generation == 0) {
        error = "invalid generation";
        return false;
    }
    if (parts == nullptr || count == 0) {
        error = "no template fragments";
        return false;
    }
    if (!ensureGenerationDir(generation)) { error = "cannot create generation directory"; return false; }
    if (!writePartsStreamed(templateBase(generation), parts, count, error)) return false;
    invalidateTemplatesFor(generation);
    return true;
}

bool CourseStore::writeTemplates(
    std::uint32_t generation,
    const std::map<std::string, std::vector<course::Event> >& templates,
    std::string& error) {
    error.clear();
    if (generation == 0) {
        error = "invalid generation";
        return false;
    }
    if (templates.size() > kMaxTemplates) {
        error = "too many templates";
        return false;
    }
    for (std::map<std::string, std::vector<course::Event> >::const_iterator it =
             templates.begin();
         it != templates.end(); ++it) {
        if (it->first.empty()) {
            error = "template name must not be empty";
            return false;
        }
        if (it->first.size() > kMaxTemplateNameBytes) {
            error = "template name too long";
            return false;
        }
    }
    std::size_t events = 0;
    const std::string json = course::toJsonTemplates(templates, events, error);
    if (json.empty()) return false;
    if (events > kMaxTemplateEvents) {
        error = "too many template events";
        return false;
    }
    if (!ensureGenerationDir(generation)) { error = "cannot create generation directory"; return false; }
    if (!writeAtomic(templateBase(generation), json, error)) return false;
    // Only this generation's cached set is stale; a running course keeps its own.
    invalidateTemplatesFor(generation);
    return true;
}

namespace {

// Loads the template set of `generation` into `slot`. On any error the slot is
// left empty, so a partial or foreign set can never be served.
bool loadIntoSlot(CourseStore& store, std::uint32_t generation, TemplateSet& slot,
                  std::string& error) {
    slot.clear();
    CourseMeta meta;
    if (!store.loadMeta(generation, meta, error)) return false;
    if (meta.layout != kLayoutTemplates) {
        // Expanded generation: nothing to resolve. The marker is still recorded
        // so loadDay() can tell "no templates required" from "not loaded".
        slot.generation = generation;
        slot.loaded = true;
        slot.events = 0;
        return true;
    }
    std::map<std::string, std::vector<course::Event> > items;
    std::size_t events = 0;
    if (!loadTemplateFile(generation, items, events, error)) {
        slot.clear();
        return false;
    }
    slot.items.swap(items);
    slot.events = events;
    slot.generation = generation;
    slot.loaded = true;
    return true;
}

}  // namespace

bool CourseStore::prepareTemplates(std::uint32_t generation, std::string& error) {
    error.clear();
    if (generation == 0) {
        error = "invalid generation";
        return false;
    }
    CacheEpoch epoch;
    {
        CacheGuard guard;
        if (findTemplateSetLocked(generation) != nullptr) return true;
        // Remember the revision this load is based on.
        epoch.begin(generation);
    }
    // Build outside the lock: LittleFS + parsing never run under it.
    TemplateSet loaded;
    if (!loadIntoSlot(*this, generation, loaded, error)) return false;
    if (g_cacheCommitHook != nullptr) g_cacheCommitHook();

    CacheGuard guard;
    TemplateCacheState& cache = templateCache();
    // The generation may have been rewritten or deleted while we were reading
    // it. Publishing the set we built would install pre-write content, so it is
    // dropped instead.
    if (!epochUnchanged(epoch, generation)) {
        error = "template generation " + std::to_string(generation) +
                " changed while loading";
        return false;
    }
    // Another task may have loaded it meanwhile; keep whichever set is complete.
    if (findTemplateSetLocked(generation) != nullptr) return true;
    TemplateSet& slot = cache.draft;
    // Short atomic replacement: swap in the new contents, then let `loaded`
    // (which now owns the previous contents) be destroyed outside the lock.
    slot.items.swap(loaded.items);
    slot.events = loaded.events;
    slot.generation = generation;
    slot.loaded = true;
    return true;
}

bool CourseStore::prepareActiveTemplates(std::uint32_t generation,
                                         std::string& error) {
    error.clear();
    if (generation == 0) {
        error = "invalid generation";
        return false;
    }
    CacheEpoch epoch;
    {
        CacheGuard guard;
        const TemplateCacheState& cache = templateCache();
        if (cache.active.loaded && cache.active.generation == generation) return true;
        epoch.begin(generation);
    }
    TemplateSet loaded;
    if (!loadIntoSlot(*this, generation, loaded, error)) return false;
    if (g_cacheCommitHook != nullptr) g_cacheCommitHook();

    CacheGuard guard;
    TemplateCacheState& cache = templateCache();
    if (!epochUnchanged(epoch, generation)) {
        error = "template generation " + std::to_string(generation) +
                " changed while loading";
        return false;
    }
    if (cache.active.loaded && cache.active.generation == generation) return true;
    TemplateSet& slot = cache.active;
    slot.items.swap(loaded.items);
    slot.events = loaded.events;
    slot.generation = generation;
    slot.loaded = true;
    return true;
}

bool CourseStore::templatesReady(std::uint32_t generation) const {
    CacheGuard guard;
    return findTemplateSetLocked(generation) != nullptr;
}

bool CourseStore::lookupTemplate(std::uint32_t generation, const std::string& name,
                                 std::vector<course::Event>& out,
                                 std::string& error) const {
    error.clear();
    out.clear();
    CacheGuard guard;
    const TemplateSet* set = findTemplateSetLocked(generation);
    if (set == nullptr) {
        error = "templates for generation " + std::to_string(generation) +
                " are not loaded";
        return false;
    }
    std::map<std::string, std::vector<course::Event> >::const_iterator it =
        set->items.find(name);
    if (it == set->items.end()) {
        error = "unknown template: " + name;
        return false;
    }
    out = it->second;  // <= 32 events: a small copy, not a shared pointer
    return true;
}

void CourseStore::invalidateTemplates() {
    CacheGuard guard;
    ++g_globalEpoch;
    if (g_globalEpoch == 0) g_globalEpoch = 1;
    clearTemplateCache();
}


std::size_t CourseStore::cachedTemplateCount() const {
    CacheGuard guard;
    const TemplateSet* set = activeOrDraftSet();
    return set == nullptr ? 0 : set->items.size();
}

std::size_t CourseStore::cachedTemplateEvents() const {
    CacheGuard guard;
    const TemplateSet* set = activeOrDraftSet();
    return set == nullptr ? 0 : set->events;
}

std::uint32_t CourseStore::cachedTemplateGeneration() const {
    CacheGuard guard;
    const TemplateSet* set = activeOrDraftSet();
    return set == nullptr ? 0 : set->generation;
}

namespace {

// A day reference is tiny: the events live once in templates.json. The
// generation id is stamped in so loadDay() can reject a file moved between
// generations.
std::string makeDayReferenceJson(std::uint32_t generation,
                                 const std::string& templateName) {
    return "{\"format\":\"gong-course\",\"version\":2,\"name\":\"day\",\"generation\":" +
           std::to_string(generation) + ",\"course_length\":1,\"days\":[{\"template\":\"" +
           escapeText(templateName) + "\"}]}";
}

// Collects the templates that are actually referenced by the days. Unused
// definitions are not stored: the on-flash size must follow the course, not
// the file it came from.
bool referencedTemplates(const course::Course& course,
                         std::map<std::string, std::vector<course::Event> >& out,
                         std::size_t& uniqueEvents, std::string& error) {
    out.clear();
    uniqueEvents = 0;
    for (std::size_t i = 0; i < course.days.size(); ++i) {
        const course::Day& day = course.days[i];
        if (day.hasOwnEvents) continue;
        if (day.templateName.empty()) {
            error = "day has neither template nor events";
            return false;
        }
        if (out.find(day.templateName) != out.end()) continue;
        std::map<std::string, std::vector<course::Event> >::const_iterator it =
            course.templates.find(day.templateName);
        if (it == course.templates.end()) {
            error = "unknown template: " + day.templateName;
            return false;
        }
        if (out.size() >= CourseStore::kMaxTemplates) {
            error = "too many templates";
            return false;
        }
        uniqueEvents += it->second.size();
        if (uniqueEvents > CourseStore::kMaxTemplateEvents) {
            error = "too many template events";
            return false;
        }
        out[it->first] = it->second;
    }
    return true;
}

}  // namespace

bool CourseStore::writeCompactGeneration(const course::Course& course,
                                         std::uint32_t& outGeneration,
                                         std::string& error) {
    error.clear();
    outGeneration = 0;
    if (!course::validate(course, error)) return false;
    if (course.days.empty() || course.days.size() > course::kMaxDays) {
        error = "course length out of range";
        return false;
    }

    std::map<std::string, std::vector<course::Event> > templates;
    std::size_t uniqueEvents = 0;
    if (!referencedTemplates(course, templates, uniqueEvents, error)) return false;
    if (templates.empty()) {
        // Nothing to deduplicate: the caller must use applyCourse().
        error = "course has no template references";
        return false;
    }

    std::uint32_t generation = 0;
    if (!createGeneration(generation, error)) return false;

    // templates.json first, days next, meta last: an interrupted build can
    // never look like a complete generation.
    if (!writeTemplates(generation, templates, error)) {
        std::string scratch;
        deleteGeneration(generation, scratch);
        return false;
    }
    for (std::size_t i = 0; i < course.days.size(); ++i) {
        const course::Day& day = course.days[i];
        const std::uint8_t index = static_cast<std::uint8_t>(i);
        const bool ok = day.hasOwnEvents
                            ? saveDayAtomic(generation, index, day, error)
                            : putDayReference(generation, index, day.templateName, error);
        if (!ok) {
            std::string scratch;
            deleteGeneration(generation, scratch);
            return false;
        }
    }

    if (!finishCompactGeneration(generation,
                                static_cast<std::uint8_t>(course.days.size()),
                                course.name, error)) {
        std::string scratch;
        deleteGeneration(generation, scratch);
        return false;
    }
    error.clear();
    outGeneration = generation;
    return true;
}

bool CourseStore::putDayReference(std::uint32_t generation, std::uint8_t day,
                                  const std::string& templateName,
                                  std::string& error) {
    error.clear();
    if (generation == 0 || day >= course::kMaxDays) {
        error = "day index out of range";
        return false;
    }
    if (templateName.empty()) {
        error = "template name must not be empty";
        return false;
    }
    if (templateName.size() > kMaxTemplateNameBytes) {
        error = "template name too long";
        return false;
    }
    return writeAtomic(dayBase(generation, day),
                       makeDayReferenceJson(generation, templateName), error);
}

bool CourseStore::finishCompactGeneration(std::uint32_t generation,
                                          std::uint8_t length,
                                          const std::string& name,
                                          std::string& error) {
    error.clear();
    if (generation == 0) {
        error = "invalid generation";
        return false;
    }
    if (length == 0 || length > course::kMaxDays) {
        error = "course length out of range";
        return false;
    }
    CourseMeta meta;
    meta.generation = generation;
    meta.course_length = length;
    meta.name = name;
    meta.layout = kLayoutTemplates;
    const std::string metaJson = makeMetaJson(meta, error);
    if (metaJson.empty() || !writeAtomic(metaBase(generation), metaJson, error)) {
        return false;
    }
    // Validates the layout marker, the template set and every day reference
    // against this generation only.
    return validateGeneration(generation, length, error);
}

bool CourseStore::applyCompactCourse(const course::Course& course,
                                     std::uint32_t& newGeneration,
                                     CalendarState& outState,
                                     std::string& error) {
    error.clear();
    CalendarState oldState;
    bool hasOld = false;
    if (!readCalendarIfPresent(oldState, hasOld, error)) return false;

    std::uint32_t generation = 0;
    if (!writeCompactGeneration(course, generation, error)) return false;

    CourseMeta meta;
    if (!loadMeta(generation, meta, error)) return false;

    // Same publish semantics as applyCourse(): APPLIED, no activation date,
    // no running flag, no automatic activation.
    CalendarState next;
    next.active_generation = generation;
    next.draft_generation = generation;
    next.activation_date = 0;
    next.day_index = 0;
    next.course_length = meta.course_length;
    next.flags = kApplied;
    next.failure_count = 0;
    if (!publishGeneration(oldState, next, error)) return false;
    error.clear();
    newGeneration = generation;
    outState = next;
    return true;
}

bool CourseStore::saveCompactDraft(const course::Course& course,
                                   std::uint32_t& draftGeneration,
                                   CalendarState& outState,
                                   std::string& error) {
    error.clear();
    CalendarState oldState;
    bool hasOld = false;
    if (!readCalendarIfPresent(oldState, hasOld, error)) return false;

    std::uint32_t generation = 0;
    if (!writeCompactGeneration(course, generation, error)) return false;

    CourseMeta meta;
    if (!loadMeta(generation, meta, error)) return false;

    CalendarState next = oldState;
    next.draft_generation = generation;
    if (!hasOld) {
        next.active_generation = 0;
        next.activation_date = 0;
        next.day_index = 0;
        next.course_length = meta.course_length;
        next.flags = 0;
        next.failure_count = 0;
    }
    if (!saveCalendar(next, error)) {
        std::string scratch;
        deleteGeneration(generation, scratch);
        return false;
    }
    if (hasOld && oldState.draft_generation > 0 &&
        oldState.draft_generation != generation &&
        oldState.draft_generation != oldState.active_generation) {
        std::string scratch;
        deleteGeneration(oldState.draft_generation, scratch);
    }
    error.clear();
    draftGeneration = generation;
    outState = next;
    return true;
}

namespace {

// Export cursor over templates.json. It parses the file with the same rules as
// the cache loader but keeps nothing: the template cache is left untouched, a
// day edit or a running course is not disturbed, and only one raw file plus one
// fragment is alive at a time.
struct TemplateExportState {
    bool active;
    std::string raw;
    std::vector<TemplateSlice> slices;
    std::size_t next;

    TemplateExportState() : active(false), next(0) {}
};

TemplateExportState& templateExport() {
    static TemplateExportState state;
    return state;
}

void clearTemplateExport() {
    TemplateExportState& state = templateExport();
    state.active = false;
    state.raw.clear();
    state.raw.shrink_to_fit();
    state.slices.clear();
    state.slices.shrink_to_fit();
    state.next = 0;
}

}  // namespace

void CourseStore::releaseExport() {
    clearTemplateExport();
}

bool CourseStore::templateExportNames(std::vector<std::string>& out) const {
    out.clear();
    const TemplateExportState& state = templateExport();
    if (!state.active) return false;
    for (std::size_t i = 0; i < state.slices.size(); ++i) {
        out.push_back(state.slices[i].name);
    }
    return true;
}

bool CourseStore::loadDayDescriptor(std::uint32_t generation, std::uint8_t day,
                                    bool& isReference, std::string& templateName,
                                    std::vector<course::Event>& events,
                                    std::string& error) {
    error.clear();
    isReference = false;
    templateName.clear();
    events.clear();
    if (generation == 0 || day >= course::kMaxDays) {
        error = "day index out of range";
        return false;
    }
    std::string json;
    if (!readFileWithCrc(dayBase(generation, day) + ".json", json, error)) return false;
    course::Course one;
    if (!course::fromJsonUnresolved(json, one, error)) return false;
    if (one.generation != generation) {
        error = "day generation mismatch";
        return false;
    }
    if (one.days.size() != 1) {
        error = "day file must contain one day";
        return false;
    }
    const course::Day& parsed = one.days[0];
    if (parsed.hasOwnEvents) {
        events = parsed.events;
        return true;
    }
    if (parsed.templateName.empty()) {
        error = "day has neither template nor events";
        return false;
    }
    isReference = true;
    templateName = parsed.templateName;
    return true;
}

bool CourseStore::openTemplateExport(std::uint32_t generation, std::string& error) {
    error.clear();
    clearTemplateExport();
    if (generation == 0) {
        error = "invalid generation";
        return false;
    }
    TemplateExportState& state = templateExport();
    if (!readFileWithCrc(templateBase(generation) + ".json", state.raw, error)) return false;
    TemplateScanner scanner(state.raw);
    if (!scanner.scan(state.slices, error)) {
        clearTemplateExport();
        return false;
    }
    state.next = 0;
    state.active = true;
    return true;
}

bool CourseStore::nextTemplateExportChunk(std::string& chunk, bool& done,
                                          std::string& error) {
    error.clear();
    done = false;
    chunk.clear();
    TemplateExportState& state = templateExport();
    if (!state.active) {
        error = "template export not started";
        return false;
    }
    if (state.next >= state.slices.size()) {
        clearTemplateExport();
        done = true;
        return true;
    }
    const TemplateSlice& slice = state.slices[state.next++];
    chunk.reserve(slice.name.size() + slice.length + 8);
    chunk += '"';
    chunk += escapeText(slice.name);
    chunk += "\":";
    chunk.append(state.raw, slice.begin, slice.length);
    return true;
}

bool CourseStore::lastFireStatus(LastFire& out, bool& present, std::string& error) {
    present = false;
    error.clear();
    nvs_handle_t handle;
    char raw[128];
    size_t size = sizeof(raw);
    esp_err_t rc = nvs_open(kNamespace,NVS_READONLY,&handle);
    if (rc != ESP_OK) { error = "cannot open NVS"; return false; }
    rc = nvs_get_str(handle,kLastFireKey,raw,&size);
    nvs_close(handle);
    if (rc == ESP_ERR_NVS_NOT_FOUND) return true;
    if (rc != ESP_OK) { error = "last_fire read failed"; return false; }
    present = true;
    return readLastFireBlob(raw,out,error);
}

bool CourseStore::loadLastFire(LastFire& out, std::string& error) {
    bool present;
    return lastFireStatus(out,present,error) && present;
}

bool CourseStore::saveLastFire(const LastFire& value, std::string& error) {
    error.clear();
    const std::string blob = makeLastFireBlob(value);
    Preferences prefs;
    if (!prefs.begin(kNamespace, false)) {
        error = "cannot open NVS";
        return false;
    }
    const size_t written = prefs.putString(kLastFireKey, toArduino(blob));
    prefs.end();
    if (written != blob.size()) {
        error = "last_fire NVS write failed";
        return false;
    }
    return true;
}

bool CourseStore::clearLastFire(std::string& error) {
    error.clear();
    Preferences prefs;
    if (!prefs.begin(kNamespace, false)) {
        error = "cannot open NVS";
        return false;
    }
    if (!prefs.isKey(kLastFireKey)) {
        prefs.end();
        return true;
    }
    const bool removed = prefs.remove(kLastFireKey);
    prefs.end();
    if (!removed) {
        error = "last_fire NVS remove failed";
        return false;
    }
    return true;
}

}  // namespace course_store
