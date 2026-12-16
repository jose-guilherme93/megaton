// Structured performance telemetry (megaton_perf.h): perf.jsonl and perf_summary.json.
//
// Everything is written under one mutex from ordinary threads (the renderer, the game thread for slow file reads and
// compiles, the launcher thread for marks). The only frequent record is the interval (5 s, or 1 s with perf_log=2);
// slow events are capped per cause and in total so a storm cannot flood the SD card. All state is fixed size.
#include "megaton_perf.h"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <time.h>

namespace {

constexpr int kCauses = 16;
constexpr int kMarksKept = 64;
constexpr uint32_t kSlowPerCause = 400;      // lines written per cause
constexpr uint32_t kSlowTotal = 2000;        // lines written in a run
constexpr int kHist = kPerfHistBuckets;      // frame-time buckets, 1 ms each (the last one is 200 ms and up)

std::mutex g_mx;
FILE* g_out;
bool g_initialized;
bool g_run_written;
int g_level;
std::string g_dir, g_path, g_sum_path;
std::string g_meta;                         // run record members, "key":value,... (no braces)
std::string g_settings_meta;                // members of the run record's "settings" object
std::chrono::steady_clock::time_point g_t0;
uint64_t g_t0_unix;

// aggregate of the intervals, for perf_summary.json
uint64_t g_intervals, g_frames, g_hist_all[kHist];
double g_fps_min = 1e30, g_fps_max, g_fps_sum;
uint64_t g_host_heap_max, g_guest_largest_min = ~0ull;
uint32_t g_marks, g_marks_kept;
char g_mark_labels[kMarksKept][28];

struct Cause { char name[24]; uint32_t n_all, written; };
Cause g_causes[kCauses];
int g_cause_n;
uint32_t g_slow_written;

void esc(std::string& o, const char* s)
{
    for (; s && *s; ++s)
    {
        const unsigned char c = (unsigned char)*s;
        switch (c)
        {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char b[8];
                snprintf(b, sizeof b, "\\u%04x", c);
                o += b;
            }
            else
                o += (char)c;
        }
    }
}

void addf(std::string& o, const char* fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) o.append(b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
}

double t_s()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
}

// The run record: written before the first other record, with whatever meta/settings were registered by then.
void ensure_run()
{
    if (g_run_written || !g_out) return;
    g_run_written = true;
    std::string o = "{\"type\":\"run\",\"schema\":1";
    addf(o, ",\"unix\":%llu", (unsigned long long)time(nullptr));
    addf(o, ",\"t0_unix\":%llu", (unsigned long long)g_t0_unix);
    if (!g_meta.empty()) { o += ','; o += g_meta; }
    if (!g_settings_meta.empty()) { o += ",\"settings\":{"; o += g_settings_meta; o += '}'; }
    o += "}\n";
    fputs(o.c_str(), g_out);
    fflush(g_out);
}

template <class A> double pct(const A& h, uint64_t n, double q)
{
    if (!n) return 0;
    const double want = q * (double)n;
    uint64_t acc = 0;
    for (int i = 0; i < kHist; ++i)
    {
        acc += (uint64_t)h[i];
        if ((double)acc >= want) return i >= kHist - 1 ? (double)(kHist - 1) : (double)i;
    }
    return (double)(kHist - 1);
}

void write_summary(bool final)
{
    if (!g_out) return;
    ensure_run();
    fflush(g_out);
    std::string o = "{\"type\":\"summary\",\"schema\":1";
    addf(o, ",\"final\":%s", final ? "true" : "false");
    addf(o, ",\"unix\":%llu", (unsigned long long)time(nullptr));
    addf(o, ",\"t_s\":%.1f", t_s());
    addf(o, ",\"intervals\":%llu,\"frames\":%llu", (unsigned long long)g_intervals, (unsigned long long)g_frames);
    addf(o, ",\"fps\":{\"min\":%.1f,\"avg\":%.1f,\"max\":%.1f}", g_intervals ? g_fps_min : 0.0,
         g_intervals ? g_fps_sum / (double)g_intervals : 0.0, g_fps_max);
    addf(o, ",\"frame_ms\":{\"p50\":%.1f,\"p95\":%.1f,\"p99\":%.1f}", pct(g_hist_all, g_frames, 0.50),
         pct(g_hist_all, g_frames, 0.95), pct(g_hist_all, g_frames, 0.99));
    o += ",\"slow_by_cause\":{";
    bool first = true;
    for (int i = 0; i < g_cause_n; ++i)
    {
        if (!g_causes[i].n_all) continue;
        addf(o, "%s\"%s\":%u", first ? "" : ",", g_causes[i].name, g_causes[i].n_all);
        first = false;
    }
    o += "},\"marks\":[";
    for (uint32_t i = 0; i < g_marks_kept; ++i)
    {
        if (i) o += ',';
        o += '"';
        esc(o, g_mark_labels[i]);
        o += '"';
    }
    o += "]";
    addf(o, ",\"host_heap_mb_max\":%llu", (unsigned long long)g_host_heap_max);
    addf(o, ",\"guest_largest_kb_min\":%llu", g_guest_largest_min == ~0ull ? 0ull : (unsigned long long)g_guest_largest_min);
    o += "}\n";
    if (FILE* f = fopen(g_sum_path.c_str(), "wb"))
    {
        fputs(o.c_str(), f);
        fclose(f);
    }
}

}  // namespace

void perf_frame_stats(const uint32_t* hist, uint64_t frames, double span_s, PerfFrameStats* out)
{
    if (!out) return;
    *out = PerfFrameStats{};
    if (!hist || !frames) return;
    out->avg_ms = span_s * 1e3 / (double)frames;
    out->p50_ms = pct(hist, frames, 0.50);
    out->p95_ms = pct(hist, frames, 0.95);
    out->p99_ms = pct(hist, frames, 0.99);
    uint64_t o22 = 0, o33 = 0, o40 = 0, o60 = 0, o100 = 0;
    for (int i = 0; i < kHist; ++i)
    {
        const uint64_t n = hist[i];
        if (i > 22) o22 += n;
        if (i > 33) o33 += n;
        if (i > 40) o40 += n;
        if (i > 60) o60 += n;
        if (i > 100) o100 += n;
    }
    out->over_22 = (uint32_t)o22;
    out->over_33 = (uint32_t)o33;
    out->over_40 = (uint32_t)o40;
    out->over_60 = (uint32_t)o60;
    out->over_100 = (uint32_t)o100;
}

bool perf_log_init(const char* game_dir, int level)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (g_initialized) return g_out != nullptr;
    g_initialized = true;
    g_level = level < 0 ? 0 : level > 2 ? 2 : level;
    if (!g_level || !game_dir || !*game_dir) return false;
    g_dir = game_dir;
    g_path = g_dir + "/perf.jsonl";
    g_sum_path = g_dir + "/perf_summary.json";
    g_out = fopen(g_path.c_str(), "w");
    if (!g_out) { g_path.clear(); g_sum_path.clear(); return false; }
    setvbuf(g_out, nullptr, _IOFBF, 1 << 14);
    g_t0 = std::chrono::steady_clock::now();
    g_t0_unix = (uint64_t)time(nullptr);
    return true;
}

int perf_log_level()
{
    std::lock_guard<std::mutex> lk(g_mx);
    return g_level;
}

bool perf_log_on()
{
    std::lock_guard<std::mutex> lk(g_mx);
    return g_level != 0 && g_out != nullptr;
}

void perf_log_meta(const char* key, const char* value)
{
    if (!key || !value) return;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_meta.empty()) g_meta += ',';
    g_meta += '"';
    esc(g_meta, key);
    g_meta += "\":\"";
    esc(g_meta, value);
    g_meta += '"';
}

void perf_log_setting(const char* key, const char* value)
{
    if (!key || !value) return;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_settings_meta.empty()) g_settings_meta += ',';
    g_settings_meta += '"';
    esc(g_settings_meta, key);
    g_settings_meta += "\":\"";
    esc(g_settings_meta, value);
    g_settings_meta += '"';
}

void perf_log_interval(const PerfInterval& in)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_out) return;
    ensure_run();
    const double t = t_s();
    std::string o = "{\"type\":\"interval\"";
    addf(o, ",\"t_s\":%.3f,\"span_s\":%.3f,\"frames\":%llu,\"fps\":%.1f", t, in.span_s,
         (unsigned long long)in.frames, in.fps);
    addf(o, ",\"frame_ms\":{\"avg\":%.1f,\"p50\":%.1f,\"p95\":%.1f,\"p99\":%.1f,\"max\":%.1f}", in.frame_avg_ms,
         in.frame_p50_ms, in.frame_p95_ms, in.frame_p99_ms, in.frame_max_ms);
    addf(o, ",\"over_ms\":{\"22\":%u,\"33\":%u,\"40\":%u,\"60\":%u,\"100\":%u}", in.over_22, in.over_33,
         in.over_40, in.over_60, in.over_100);
    addf(o, ",\"renderer_pct\":{\"game\":%.1f,\"vsync\":%.1f,\"gpu\":%.1f,\"works\":%.1f}", in.renderer_game_pct,
         in.renderer_vsync_pct, in.renderer_gpu_pct, in.renderer_works_pct);
    addf(o, ",\"main_pct\":{\"sleep\":%.1f,\"wait_threads\":%.1f,\"platform\":%.1f}", in.main_sleep_pct,
         in.main_wait_threads_pct, in.platform_pct);
    addf(o, ",\"gpu_busy_ms\":%.2f,\"present_wait_pct\":%.1f,\"frames_ahead\":%u", in.gpu_busy_ms,
         in.present_wait_pct, in.frames_ahead);
    addf(o, ",\"draws\":%llu,\"passes\":%llu,\"copies\":%llu,\"pipelines\":%llu,\"shaders\":%llu,\"variants\":%llu",
         (unsigned long long)in.draws, (unsigned long long)in.passes, (unsigned long long)in.copies,
         (unsigned long long)in.pipelines, (unsigned long long)in.shaders, (unsigned long long)in.variants);
    addf(o, ",\"guest_heap_kb\":{\"used\":%llu,\"free\":%llu,\"largest\":%llu,\"blocks\":%llu}",
         (unsigned long long)in.guest_heap_used_kb, (unsigned long long)in.guest_heap_free_kb,
         (unsigned long long)in.guest_heap_largest_kb, (unsigned long long)in.guest_blocks);
    addf(o, ",\"host_heap_mb\":%llu,\"pcache_kb\":%u,\"aa\":%d}\n", (unsigned long long)in.host_heap_mb, in.pcache_kb,
         in.aa);
    fputs(o.c_str(), g_out);
    fflush(g_out);

    ++g_intervals;
    g_frames += in.frames;
    if (in.frames)
    {
        if (in.fps < g_fps_min) g_fps_min = in.fps;
        if (in.fps > g_fps_max) g_fps_max = in.fps;
        g_fps_sum += in.fps;
    }
    for (int i = 0; i < kHist; ++i) g_hist_all[i] += in.hist[i];
    if (in.host_heap_mb > g_host_heap_max) g_host_heap_max = in.host_heap_mb;
    if (in.guest_heap_largest_kb < g_guest_largest_min) g_guest_largest_min = in.guest_heap_largest_kb;
}

void perf_log_mark(const char* label)
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_out) return;
    ensure_run();
    ++g_marks;
    std::string o = "{\"type\":\"mark\"";
    addf(o, ",\"n\":%u,\"t_s\":%.3f,\"label\":\"", g_marks, t_s());
    esc(o, label ? label : "");
    o += "\"}\n";
    fputs(o.c_str(), g_out);
    fflush(g_out);
    if (g_marks_kept < kMarksKept)
    {
        snprintf(g_mark_labels[g_marks_kept], sizeof g_mark_labels[0], "%s", label ? label : "");
        ++g_marks_kept;
    }
}

void perf_log_slow(const char* cause, const char* detail, double ms)
{
    if (!cause) return;
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_out) return;
    ensure_run();
    Cause* c = nullptr;
    for (int i = 0; i < g_cause_n; ++i)
        if (!strncmp(g_causes[i].name, cause, sizeof g_causes[i].name - 1)) { c = &g_causes[i]; break; }
    if (!c && g_cause_n < kCauses)
    {
        c = &g_causes[g_cause_n++];
        snprintf(c->name, sizeof c->name, "%s", cause);
        c->n_all = c->written = 0;
    }
    if (!c) return;
    ++c->n_all;
    if (c->written >= kSlowPerCause || g_slow_written >= kSlowTotal) return;
    ++c->written;
    ++g_slow_written;
    std::string o = "{\"type\":\"slow\"";
    addf(o, ",\"t_s\":%.3f,\"cause\":\"", t_s());
    esc(o, cause);
    o += "\",\"detail\":\"";
    esc(o, detail ? detail : "");
    addf(o, "\",\"ms\":%.1f}\n", ms);
    fputs(o.c_str(), g_out);
    fflush(g_out);
}

void perf_log_summary(bool final)
{
    std::lock_guard<std::mutex> lk(g_mx);
    write_summary(final);
}

const char* perf_log_path()
{
    std::lock_guard<std::mutex> lk(g_mx);
    return g_path.c_str();
}

const char* perf_log_summary_path()
{
    std::lock_guard<std::mutex> lk(g_mx);
    return g_sum_path.c_str();
}
