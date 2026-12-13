// PAL DirectShow: the filter graph the game's music player builds around its own decoder filter (RunAudioChannel
// 0x830b30). The graph accepts the filter, runs on a clock and reports position, duration and completion, so the music
// logic advances tracks as on Windows. CoCreateInstance(CLSID_FilterGraph) creates it. What is heard: in the browser the
// page's player (sink below); on native hosts built with FNV_HAVE_MPG123, a player here that streams the MP3 with
// libmpg123 into the DirectSound mixer (pal_sound_add_source), following the graph's play/pause/stop/seek/volume.
#include "pal_com.h"
#include "pal_sound.h"

#include <math.h>
#include <stdio.h>
#include <map>
#include <vector>
#ifdef FNV_HAVE_MPG123
#include <mpg123.h>
#endif

#include <string.h>

#include <string>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include <chrono>
#include <mutex>

namespace {
#define A(i) harg(s, (i))
#define RET(v, n) return hret(s, (uint32_t)(v), (n))
const double kTrackSeconds = 120.0;          // nominal length (the decoder filter is not asked)

double now_s()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool g_sink;                                 // a music player is attached (browser)

// the player: 1 play from position, 2 pause, 3 stop, 4 volume, 5 seek. The browser's is the page's
// (web/recomp/index.html fnvMusic); the native one is after Graph. Called with the graph's lock held.
void sink(uintptr_t id, int cmd, const std::string& file, int32_t volume, double pos);
#ifdef __EMSCRIPTEN__
void sink(uintptr_t id, int cmd, const std::string& file, int32_t volume, double pos)
{
    if (!g_sink) return;
    MAIN_THREAD_EM_ASM({
        if (globalThis.fnvMusic) globalThis.fnvMusic($0, $1, UTF8ToString($2), $3, $4);
    }, (uint32_t)id, cmd, file.c_str(), volume, pos);
}
#elif !defined(FNV_HAVE_MPG123)
void sink(uintptr_t, int, const std::string&, int32_t, double) {}
#endif

struct Graph
{
    uint32_t filter = 0;
    std::string file;                        // the track (pal_media_last_open when the graph was made)
    double duration = 0;                     // from the page once it has decoded the file (0: not known yet)
    int state = 0;                           // 0 stopped, 1 paused, 2 running
    double pos = 0, started = 0;             // position at the last state change, and when it started running
    bool completed = false, reported = false;
    int refs = 1;                            // across all six interfaces: the last Release ends playback
    int32_t volume = 0, balance = 0;
    uint32_t obj[6] = {};                    // filter graph/builder, control, audio, position, event, seeking
    std::mutex mx;
    double position()
    {
        double p = state == 2 ? pos + now_s() - started : pos;
        double len = duration > 0 ? duration : kTrackSeconds;
        if (p >= len) { p = len; completed = true; }
        return p;
    }
};
Graph* G(FnvCpu& s) { return (Graph*)com_host(A(0)); }

#ifdef FNV_HAVE_MPG123
// ---- the native player: one decoder per graph, pulled by the mixer thread -----------------------------------------
struct Track
{
    mpg123_handle* mh = nullptr;
    long rate = 44100;
    int channels = 2;
    bool playing = false, ended = false;
    float gain = 1;
    std::vector<int16_t> buf;          // decoded frames, interleaved
    size_t frames = 0;                 // frames in buf
    double at = 0;                     // read position in buf (fractional frames, for resampling)
};
std::mutex g_music_mx;
std::map<uintptr_t, Track*> g_tracks;

float vol_gain(int32_t v) { return v <= -10000 ? 0.f : powf(10.f, v / 2000.f); }   // hundredths of a dB

bool refill(Track* t)
{
    // keep the last frame (linear interpolation reads one ahead)
    size_t keep = t->frames ? 1 : 0;
    if (keep) std::copy(t->buf.end() - t->channels, t->buf.end(), t->buf.begin());
    t->at -= (double)(t->frames - keep);
    t->buf.resize((4096 + keep) * t->channels);
    size_t done = 0;
    int r = mpg123_read(t->mh, (unsigned char*)(t->buf.data() + keep * t->channels), 4096 * t->channels * 2, &done);
    size_t got = done / (2 * t->channels);
    t->frames = keep + got;
    t->buf.resize(t->frames * t->channels);
    if (!got && r != MPG123_OK && r != MPG123_NEW_FORMAT) t->ended = true;
    return got > 0;
}

void music_mix(float* out, uint32_t n)
{
    std::lock_guard<std::mutex> lk(g_music_mx);
    for (auto& kv : g_tracks)
    {
        Track* t = kv.second;
        if (!t->playing || t->ended) continue;
        double step = (double)t->rate / PAL_AUDIO_RATE;
        for (uint32_t i = 0; i < n; ++i)
        {
            while (t->at + 1 >= (double)t->frames)
                if (!refill(t)) break;
            if (t->at + 1 >= (double)t->frames) break;             // end of the track
            size_t f = (size_t)t->at;
            float k = (float)(t->at - f);
            const int16_t* a = &t->buf[f * t->channels];
            const int16_t* b = a + t->channels;
            float l = (a[0] + (b[0] - a[0]) * k) / 32768.f;
            float r = t->channels > 1 ? (a[1] + (b[1] - a[1]) * k) / 32768.f : l;
            out[2 * i] += l * t->gain;
            out[2 * i + 1] += r * t->gain;
            t->at += step;
        }
    }
}

void seek(Track* t, double pos)
{
    mpg123_seek(t->mh, (off_t)(pos * t->rate), SEEK_SET);
    t->frames = 0;
    t->at = 0;
    t->ended = false;
}

void sink(uintptr_t id, int cmd, const std::string& file, int32_t volume, double pos)
{
    static bool once = [] {
        mpg123_init();
        pal_sound_add_source(music_mix);
        return true;
    }();
    (void)once;
    std::lock_guard<std::mutex> lk(g_music_mx);
    Track*& t = g_tracks[id];
    if (cmd == 3)
    {
        if (t)
        {
            mpg123_close(t->mh); mpg123_delete(t->mh); delete t;
            char m[400];
            snprintf(m, sizeof m, "[music] stopped %s (%zu playing)\n", file.c_str(), g_tracks.size() - 1);
            fnv_host_log(m);
        }
        g_tracks.erase(id);
        return;
    }
    if (!t)
    {
        if (cmd != 1) { g_tracks.erase(id); return; }
        t = new Track;
        t->mh = mpg123_new(nullptr, nullptr);
        int enc = 0;
        if (!t->mh || mpg123_open(t->mh, file.c_str()) != MPG123_OK ||
            mpg123_getformat(t->mh, &t->rate, &t->channels, &enc) != MPG123_OK)
        {
            char m[400];
            snprintf(m, sizeof m, "[music] cannot open %s\n", file.c_str());
            fnv_host_log(m);
            if (t->mh) mpg123_delete(t->mh);
            delete t;
            g_tracks.erase(id);
            return;
        }
        mpg123_format_none(t->mh);
        mpg123_format(t->mh, t->rate, t->channels, MPG123_ENC_SIGNED_16);
        // mpg123_scan walks the whole file to build an exact length and seek table, and it ran on the game's thread: every
        // music change froze the game for 2-3 s (the stall watch caught it inside IMediaControl::Run). Most tracks carry
        // a VBR/Xing header that gives the same length from the first pages, so only scan when there is none.
        const double t_open = now_s();
        off_t len = mpg123_length(t->mh);
        bool scanned = false;
        if (len <= 0)
        {
            mpg123_scan(t->mh);
            len = mpg123_length(t->mh);
            scanned = true;
        }
        Graph* g = (Graph*)id;
        if (len > 0) g->duration = (double)len / t->rate;         // the graph's lock is held by our caller
        char m[400];
        snprintf(m, sizeof m, "[music] %s: %ld Hz, %d ch, %.1f s (%s, %.0f ms)\n", file.c_str(), t->rate, t->channels,
                 g->duration, scanned ? "scanned" : "header", (now_s() - t_open) * 1e3);
        fnv_host_log(m);
    }
    t->gain = vol_gain(volume);
    if (cmd == 1) { seek(t, pos); t->playing = true; }
    else if (cmd == 2) t->playing = false;
    else if (cmd == 5) seek(t, pos);
}
#endif

void qi(FnvCpu& s)
{
    Graph* g = G(s);
    uint32_t d1 = M32(A(1)), out = A(2);
    int i = d1 == 0x56a868a9u || d1 == 0x56a8689fu || d1 == 0 ? 0 : d1 == 0x56a868b1u ? 1 : d1 == 0x56a868b3u ? 2 :
            d1 == 0x56a868b2u ? 3 : (d1 == 0x56a868b6u || d1 == 0x56a868c0u) ? 4 : d1 == 0x36b73880u ? 5 : -1;
    if (i < 0 || !g->obj[i]) { M32(out) = 0; RET(0x80004002u, 3); }
    M32(out) = g->obj[i];
    ++M32(g->obj[i] + 8);
    { std::lock_guard<std::mutex> lk(g->mx); ++g->refs; }
    RET(0, 3);
}
// AddRef/Release for every interface of the graph: the graph lives while any interface is held. Releasing the last
// one stops its track (the game ends music by dropping the graph, not with IMediaControl::Stop).
void addref(FnvCpu& s)
{
    Graph* g = G(s);
    std::lock_guard<std::mutex> lk(g->mx);
    ++g->refs;
    RET(++M32(A(0) + 8), 1);
}
void release(FnvCpu& s)
{
    Graph* g = G(s);
    uint32_t self = A(0);
    if (M32(self + 8)) --M32(self + 8);
    std::lock_guard<std::mutex> lk(g->mx);
    if (g->refs > 0 && --g->refs == 0 && g->state != 0)
    {
        g->state = 0;
        sink((uintptr_t)g, 3, g->file, g->volume, 0);
    }
    RET(M32(self + 8), 1);
}
void ok(FnvCpu& s, int n) { hret(s, 0, n); }
void ok1(FnvCpu& s) { ok(s, 1); }
void ok2(FnvCpu& s) { ok(s, 2); }
void ok3(FnvCpu& s) { ok(s, 3); }
void ok4(FnvCpu& s) { ok(s, 4); }
void ok6(FnvCpu& s) { ok(s, 6); }
void ok9(FnvCpu& s) { ok(s, 9); }
void notimpl(FnvCpu& s, int n) { hret(s, 0x80004001u, n); }

// IFilterGraph / IGraphBuilder
void gb_AddFilter(FnvCpu& s) { Graph* g = G(s); g->filter = A(1); if (A(1)) ++M32(A(1) + 8); RET(0, 3); }

// IMediaControl
void mc_set(FnvCpu& s, int st)
{
    Graph* g = G(s);
    std::lock_guard<std::mutex> lk(g->mx);
    g->pos = g->position();
    if (st == 0) g->pos = g->completed ? 0 : g->pos;
    int was = g->state;
    g->state = st;
    g->started = now_s();
    if (st == 2 && was != 2) sink((uintptr_t)g, 1, g->file, g->volume, g->pos);
    else if (st == 1 && was == 2) sink((uintptr_t)g, 2, g->file, g->volume, g->pos);
    else if (st == 0 && was != 0) sink((uintptr_t)g, 3, g->file, g->volume, 0);
}
void mc_Run(FnvCpu& s) { mc_set(s, 2); RET(0, 1); }
void mc_Pause(FnvCpu& s) { mc_set(s, 1); RET(0, 1); }
void mc_Stop(FnvCpu& s) { mc_set(s, 0); RET(0, 1); }
void mc_GetState(FnvCpu& s) { M32(A(2)) = (uint32_t)G(s)->state; RET(0, 3); }

// IBasicAudio
void ba_put_Volume(FnvCpu& s)
{
    Graph* g = G(s);
    if (g->volume != (int32_t)A(1)) { g->volume = (int32_t)A(1); sink((uintptr_t)g, 4, g->file, g->volume, 0); }
    RET(0, 2);
}
void ba_get_Volume(FnvCpu& s) { M32(A(1)) = (uint32_t)G(s)->volume; RET(0, 2); }
void ba_put_Balance(FnvCpu& s) { G(s)->balance = (int32_t)A(1); RET(0, 2); }
void ba_get_Balance(FnvCpu& s) { M32(A(1)) = (uint32_t)G(s)->balance; RET(0, 2); }

// IMediaPosition (REFTIME = double seconds; by-value doubles take two stack words)
void put_double(uint32_t p, double v) { memcpy((void*)gptr(p), &v, 8); }
double arg_double(FnvCpu& s, int i) { double v; uint32_t w[2] = {A(i), A(i + 1)}; memcpy(&v, w, 8); return v; }
void mp_get_Duration(FnvCpu& s) { Graph* g = G(s); put_double(A(1), g->duration > 0 ? g->duration : kTrackSeconds); RET(0, 2); }
void mp_put_CurrentPosition(FnvCpu& s)
{
    Graph* g = G(s);
    std::lock_guard<std::mutex> lk(g->mx);
    g->pos = arg_double(s, 1);
    g->started = now_s();
    g->completed = g->reported = false;
    if (g->state == 2) sink((uintptr_t)g, 5, g->file, g->volume, g->pos);
    RET(0, 3);
}
void mp_get_CurrentPosition(FnvCpu& s) { Graph* g = G(s); std::lock_guard<std::mutex> lk(g->mx); put_double(A(1), g->position()); RET(0, 2); }
void mp_get_double_zero(FnvCpu& s) { put_double(A(1), 0); RET(0, 2); }
void mp_get_Rate(FnvCpu& s) { put_double(A(1), 1.0); RET(0, 2); }
void mp_put_double(FnvCpu& s) { RET(0, 3); }
void mp_Can(FnvCpu& s) { M32(A(1)) = 0xffffffffu; RET(0, 2); }       // OATRUE

// IMediaEvent(Ex)
void me_GetEventHandle(FnvCpu& s) { M32(A(1)) = 0; RET(0, 2); }
void me_GetEvent(FnvCpu& s)
{
    Graph* g = G(s);
    std::lock_guard<std::mutex> lk(g->mx);
    g->position();
    if (g->completed && !g->reported)
    {
        g->reported = true;
        M32(A(1)) = 1;                                                // EC_COMPLETE
        M32(A(2)) = 0;
        M32(A(3)) = 0;
        RET(0, 5);
    }
    RET(0x80004004u, 5);                                              // E_ABORT: no event
}
void me_WaitForCompletion(FnvCpu& s) { M32(A(2)) = 0; RET(0x80040013u, 3); }

// IDispatch's four methods, shared by the dispatch-based interfaces
ComCustom disp(const char* n, uint32_t b) { return ComCustom{n, b, [](FnvCpu& s) { hret(s, 0x80004001u, 0); }}; }

ComClass* graph_class(int i)
{
    static ComClass* cls[6];
    if (cls[i]) return cls[i];
    switch (i)
    {
    case 0:
        cls[0] = com_class_custom("IGraphBuilder", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, addref}, {"Release", 4, release}, {"AddFilter", 12, gb_AddFilter},
            {"RemoveFilter", 8, ok2}, {"EnumFilters", 8, [](FnvCpu& s) { notimpl(s, 2); }},
            {"FindFilterByName", 12, [](FnvCpu& s) { M32(A(2)) = 0; hret(s, 0x80040216u, 3); }},
            {"ConnectDirect", 16, ok4}, {"Reconnect", 8, ok2}, {"Disconnect", 8, ok2}, {"SetDefaultSyncSource", 4, ok1},
            {"Connect", 12, ok3}, {"Render", 8, ok2}, {"RenderFile", 12, ok3}, {"AddSourceFilter", 16, ok4},
            {"SetLogFile", 8, ok2}, {"Abort", 4, ok1}, {"ShouldOperationContinue", 4, ok1}});
        break;
    case 1:
        cls[1] = com_class_custom("IMediaControl", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, addref}, {"Release", 4, release},
            {"GetTypeInfoCount", 8, nullptr}, {"GetTypeInfo", 16, nullptr}, {"GetIDsOfNames", 24, nullptr}, {"Invoke", 36, nullptr},
            {"Run", 4, mc_Run}, {"Pause", 4, mc_Pause}, {"Stop", 4, mc_Stop}, {"GetState", 12, mc_GetState},
            {"RenderFile", 8, ok2}, {"AddSourceFilter", 12, ok3}, {"get_FilterCollection", 8, ok2},
            {"get_RegFilterCollection", 8, ok2}, {"StopWhenReady", 4, mc_Stop}});
        break;
    case 2:
        cls[2] = com_class_custom("IBasicAudio", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, addref}, {"Release", 4, release},
            {"GetTypeInfoCount", 8, nullptr}, {"GetTypeInfo", 16, nullptr}, {"GetIDsOfNames", 24, nullptr}, {"Invoke", 36, nullptr},
            {"put_Volume", 8, ba_put_Volume}, {"get_Volume", 8, ba_get_Volume}, {"put_Balance", 8, ba_put_Balance},
            {"get_Balance", 8, ba_get_Balance}});
        break;
    case 3:
        cls[3] = com_class_custom("IMediaPosition", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, addref}, {"Release", 4, release},
            {"GetTypeInfoCount", 8, nullptr}, {"GetTypeInfo", 16, nullptr}, {"GetIDsOfNames", 24, nullptr}, {"Invoke", 36, nullptr},
            {"get_Duration", 8, mp_get_Duration}, {"put_CurrentPosition", 12, mp_put_CurrentPosition},
            {"get_CurrentPosition", 8, mp_get_CurrentPosition}, {"get_StopTime", 8, mp_get_Duration},
            {"put_StopTime", 12, mp_put_double}, {"get_PrerollTime", 8, mp_get_double_zero},
            {"put_PrerollTime", 12, mp_put_double}, {"put_Rate", 12, mp_put_double}, {"get_Rate", 8, mp_get_Rate},
            {"CanSeekForward", 8, mp_Can}, {"CanSeekBackward", 8, mp_Can}});
        break;
    case 4:
        cls[4] = com_class_custom("IMediaEventEx", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, addref}, {"Release", 4, release},
            {"GetTypeInfoCount", 8, nullptr}, {"GetTypeInfo", 16, nullptr}, {"GetIDsOfNames", 24, nullptr}, {"Invoke", 36, nullptr},
            {"GetEventHandle", 8, me_GetEventHandle}, {"GetEvent", 20, me_GetEvent},
            {"WaitForCompletion", 12, me_WaitForCompletion}, {"CancelDefaultHandling", 8, ok2},
            {"RestoreDefaultHandling", 8, ok2}, {"FreeEventParams", 16, ok4}, {"SetNotifyWindow", 16, ok4},
            {"SetNotifyFlags", 8, ok2}, {"GetNotifyFlags", 8, [](FnvCpu& s) { M32(A(1)) = 0; hret(s, 0, 2); }}});
        break;
    default:
        cls[5] = com_class_custom("IMediaSeeking", {{"QueryInterface", 12, qi}, {"AddRef", 4, addref}, {"Release", 4, release}});
        break;
    }
    (void)ok6; (void)ok9;
    return cls[i];
}
} // namespace

// CoCreateInstance(CLSID_FilterGraph, ...): the graph's IFilterGraph interface; 0 for other classes
uint32_t pal_dshow_create(uint32_t clsid)
{
    if (M32(clsid) != 0xe436ebb3u) return 0;
    Graph* g = new Graph;
    g->file = pal_media_last_open();
    for (int i = 0; i < 6; ++i) g->obj[i] = com_new(graph_class(i), g);
    for (int i = 1; i < 6; ++i) M32(g->obj[i] + 8) = 0;   // only the graph itself is handed out; the rest come by QI
    return g->obj[0];
}

void pal_dshow_enable_sink() { g_sink = true; }

// the page reports a track's length once decoded
extern "C"
#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE
#endif
void fnv_music_duration(uint32_t id, double seconds)
{
    Graph* g = (Graph*)(uintptr_t)id;
    std::lock_guard<std::mutex> lk(g->mx);
    g->duration = seconds;
}
