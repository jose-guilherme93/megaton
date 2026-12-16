// Structured performance telemetry for Megaton (Phase 0 of the performance plan): a JSON Lines file next to
// megaton.log that a person or an AI can read without guessing, and that tools/perf_report.py summarizes.
//
// perf.jsonl, one JSON object per line, "type" naming the record:
//   run      {"type":"run","schema":1,"unix":...,"t0_unix":...,"version":"...","settings":{...}}
//            once, before the first other line (written lazily so the settings are known)
//   interval {"type":"interval","t_s":12.0,"span_s":5.0,"frames":150,"fps":30.0,
//             "frame_ms":{"avg":33.2,"p50":33.1,"p95":40.2,"p99":55.0,"max":70.1},
//             "over_ms":{"22":0,"33":1,"40":2,"60":0,"100":0},
//             "renderer_pct":{"game":83,"vsync":0,"gpu":5,"works":12},
//             "main_pct":{"sleep":10,"wait_threads":2,"platform":8},
//             "gpu_busy_ms":15.1,"present_wait_pct":80,"frames_ahead":2,
//             "draws":8,"passes":9,"copies":134,"pipelines":3,"shaders":960,"variants":2,
//             "guest_heap_kb":{"used":1590000,"free":26000,"largest":12000,"blocks":1400000},
//             "host_heap_mb":700,"pcache_kb":12345}
//             every 5 s (perf_log=1) or 1 s (perf_log=2), from the renderer's present()
//   mark     {"type":"mark","n":1,"t_s":45.2,"label":"scene-1"}   the launcher's "Mark scene" action
//   slow     {"type":"slow","t_s":...,"cause":"bsa_read","detail":"Data/Fallout - Textures.bsa @189450c want 4816896 got 4816896","ms":61}
//             a one-off slow event (archive read, file write, pipeline or shader compile), rate limited
//   summary  the same object written to perf_summary.json: totals of the run for a light telemetry report
//
// perf_log is 0 (off, default), 1 (5 s intervals) or 2 (1 s intervals) in megaton.ini. Records are written under one
// mutex from ordinary threads; nothing here runs per instruction, and slow events are capped so a burst cannot flood
// the SD card. All t_s values share one clock (steady clock taken at init), so marks, slows and intervals align.
#pragma once
#include <stdint.h>

// Once, after megaton.ini is read. game_dir: where perf.jsonl and perf_summary.json go. false: the file could not be
// opened (the log keeps working, the telemetry does not).
bool perf_log_init(const char* game_dir, int level);
int perf_log_level();                                    // 0, 1 or 2
bool perf_log_on();                                      // level != 0

// Facts for the run record: the first one is the version, the rest are settings and clock values.
void perf_log_meta(const char* key, const char* value);   // top-level member of the run record
void perf_log_setting(const char* key, const char* value); // member of the run record's "settings" object

// Frame-time histogram buckets: 1 ms each, the last one is 200 ms and up (the summary's percentiles come from it).
enum { kPerfHistBuckets = 202 };

// Frame-time distribution from a histogram: avg from span/frames, p50/p95/p99 from the buckets, and how many frames
// ran past 22 (slower than 45 fps), 33 (30 fps), 40, 60 and 100 ms.
struct PerfFrameStats
{
    double avg_ms = 0, p50_ms = 0, p95_ms = 0, p99_ms = 0;
    uint32_t over_22 = 0, over_33 = 0, over_40 = 0, over_60 = 0, over_100 = 0;
};
void perf_frame_stats(const uint32_t* hist, uint64_t frames, double span_s, PerfFrameStats* out);

// One interval of the renderer's frame statistics (renderer_vk.cpp present()).
struct PerfInterval
{
    double span_s = 0;           // length of the interval
    uint64_t frames = 0;         // presents in it
    double fps = 0;
    uint32_t hist[kPerfHistBuckets] = {};   // frame time between presents, ms per bucket
    // frame time between presents, ms
    double frame_avg_ms = 0, frame_p50_ms = 0, frame_p95_ms = 0, frame_p99_ms = 0, frame_max_ms = 0;
    uint32_t over_22 = 0, over_33 = 0, over_40 = 0, over_60 = 0, over_100 = 0;
    // where the time went, in percent of the interval
    double renderer_game_pct = 0, renderer_vsync_pct = 0, renderer_gpu_pct = 0, renderer_works_pct = 0;
    double main_sleep_pct = 0, main_wait_threads_pct = 0, platform_pct = 0;
    double gpu_busy_ms = 0;      // average GPU time per frame
    double present_wait_pct = 0; // the game thread's wait in Present
    uint32_t frames_ahead = 0;
    // counters since the previous interval
    uint64_t draws = 0, passes = 0, copies = 0, pipelines = 0, shaders = 0, variants = 0;
    // memory at the end of the interval
    uint64_t guest_heap_used_kb = 0, guest_heap_free_kb = 0, guest_heap_largest_kb = 0, guest_blocks = 0;
    uint64_t host_heap_mb = 0;
    uint32_t pcache_kb = 0;
    int aa = 0;                 // antialiasing mode in the interval (0 off, 1 FXAA, 2 FXAA+sharpen)
};
void perf_log_interval(const PerfInterval& in);

// A scene marker: what lies between two marks is one benchmark segment (tools/perf_compare.py).
void perf_log_mark(const char* label);

// A one-off slow event; `detail` is free text (a file and offset, a shader, a call site).
void perf_log_slow(const char* cause, const char* detail, double ms);

// Writes perf_summary.json from everything so far. final=false on demand (the launcher's Save telemetry), true at
// exit. Call it before copying the telemetry bundle; it is idempotent.
void perf_log_summary(bool final);

const char* perf_log_path();                            // "" when off or failed
const char* perf_log_summary_path();
