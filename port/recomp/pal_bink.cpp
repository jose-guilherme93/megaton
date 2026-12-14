// PAL Bink (binkw32.dll) for native hosts built with FNV_HAVE_FFMPEG: the game's movies (the intro, the ending
// slides) decoded with FFmpeg's Bink demuxer and decoders. pal_user.cpp keeps the stubs that make the game skip movies
// on the other hosts.
//
// What the game uses (decompiled MoviePlayer, 0x00ec1060 Movie::Update and 0x00ec14d0): BinkOpen; the BINK struct's
// Width, Height and Frames; BinkWait to pace frames; BinkDoFrame, then BinkCopyToBufferRect per locked tile of an
// X8R8G8B8 texture (flags 3: BINKSURFACE32, B G R x in memory); BinkNextFrame; BinkPause; BinkClose. Movie sound goes
// through BinkSetSoundSystem(BinkOpenDirectSound): here it is decoded with the video and added to the DirectSound
// mixer (pal_sound_add_source), resampled to 48 kHz.
#ifdef FNV_HAVE_FFMPEG
#include "pal.h"
#include "pal_fs.h"
#include "pal_sound.h"
#include "renderer_vk.h"

#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
}

namespace {
#define A(i) harg(s, (i))
#define RET(v, n) return hret(s, (uint32_t)(v), (n))

double now_s()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// BINK (RAD's bink.h, 1.x): the fields the game reads, at their offsets
enum { B_WIDTH = 0, B_HEIGHT = 4, B_FRAMES = 8, B_FRAMENUM = 12, B_LASTFRAMENUM = 16, B_RATE = 20, B_RATEDIV = 24,
       B_SIZE = 0x200 };

struct Movie
{
    uint32_t guest = 0;                        // the BINK struct the game holds
    AVFormatContext* fmt = nullptr;
    AVCodecContext* vdec = nullptr;
    AVCodecContext* adec = nullptr;
    int vstream = -1, astream = -1;
    uint32_t w = 0, h = 0, frames = 0, rate = 30, div = 1;
    std::vector<uint8_t> bgrx;                 // the decoded frame, w * h * 4
    double start = 0, paused_at = 0;           // wall clock of frame 1; when paused (0: running)
    bool eof = false;
    std::deque<AVPacket*> vq;                  // video packets read ahead (their sound is decoded as they are read)
    // sound: interleaved stereo at the source rate, consumed by the mixer
    std::mutex amx;
    std::deque<float> audio;
    int arate = 48000;
    double apos = 0;
    uint32_t vframes = 0;
};
std::mutex g_mx;
std::map<uint32_t, Movie*> g_movies;
bool g_sound = true;                           // BinkSetSoundSystem was called (the game turns movie sound on)

Movie* movie(uint32_t b)
{
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_movies.find(b);
    return it == g_movies.end() ? nullptr : it->second;
}

void mlog(const char* fmt, const char* a, int b = 0, int c = 0, int d = 0, int e = 0)
{
    char m[512];
    snprintf(m, sizeof m, fmt, a, b, c, d, e);
    fnv_host_log(m);
}

// the mixer source: every open, running movie's sound
void movie_mix(float* out, uint32_t n)
{
    std::lock_guard<std::mutex> lk(g_mx);
    for (auto& kv : g_movies)
    {
        Movie* m = kv.second;
        if (m->paused_at || !m->start) continue;
        std::lock_guard<std::mutex> al(m->amx);
        double step = (double)m->arate / PAL_AUDIO_RATE;
        for (uint32_t i = 0; i < n; ++i)
        {
            size_t f = (size_t)m->apos;
            if ((f + 2) * 2 > m->audio.size()) break;              // starved: the video has not been decoded this far
            float k = (float)(m->apos - f);
            out[2 * i] += m->audio[2 * f] + (m->audio[2 * f + 2] - m->audio[2 * f]) * k;
            out[2 * i + 1] += m->audio[2 * f + 1] + (m->audio[2 * f + 3] - m->audio[2 * f + 1]) * k;
            m->apos += step;
        }
        size_t used = (size_t)m->apos;
        if (used)
        {
            m->audio.erase(m->audio.begin(), m->audio.begin() + 2 * used);
            m->apos -= used;
        }
    }
}

void take_audio(Movie* m, AVFrame* fr)
{
    int ch = fr->ch_layout.nb_channels;
    if (ch < 1) return;
    std::lock_guard<std::mutex> al(m->amx);
    m->arate = fr->sample_rate;
    for (int i = 0; i < fr->nb_samples; ++i)
    {
        float l, r;
        if (fr->format == AV_SAMPLE_FMT_FLTP)
        {
            l = ((const float*)fr->extended_data[0])[i];
            r = ch > 1 ? ((const float*)fr->extended_data[1])[i] : l;
        }
        else if (fr->format == AV_SAMPLE_FMT_FLT)
        {
            l = ((const float*)fr->data[0])[i * ch];
            r = ch > 1 ? ((const float*)fr->data[0])[i * ch + 1] : l;
        }
        else if (fr->format == AV_SAMPLE_FMT_S16P)
        {
            l = ((const int16_t*)fr->extended_data[0])[i] / 32768.f;
            r = ch > 1 ? ((const int16_t*)fr->extended_data[1])[i] / 32768.f : l;
        }
        else return;
        m->audio.push_back(l);
        m->audio.push_back(r);
    }
}

// YUV 4:2:0 (BT.601, studio range) to B G R x
void take_video(Movie* m, AVFrame* fr)
{
    if ((uint32_t)fr->width != m->w || (uint32_t)fr->height != m->h) return;
    if (fr->format != AV_PIX_FMT_YUV420P && fr->format != AV_PIX_FMT_YUVA420P)
    {
        // the first frames of each movie say what the decoder actually produced (a format we do not convert is a black
        // screen with working sound)
        if (m->vframes < 3)
        {
            char msg[160];
            snprintf(msg, sizeof msg, "[bink] frame %dx%d format %d (%s): not converted\n", fr->width, fr->height,
                     (int)fr->format, av_get_pix_fmt_name((AVPixelFormat)fr->format));
            fnv_host_log(msg);
        }
        return;
    }
    for (uint32_t y = 0; y < m->h; ++y)
    {
        const uint8_t* Y = fr->data[0] + y * fr->linesize[0];
        const uint8_t* U = fr->data[1] + (y / 2) * fr->linesize[1];
        const uint8_t* V = fr->data[2] + (y / 2) * fr->linesize[2];
        uint8_t* o = &m->bgrx[(size_t)y * m->w * 4];
        for (uint32_t x = 0; x < m->w; ++x)
        {
            int c = (Y[x] - 16) * 298, d = U[x / 2] - 128, e = V[x / 2] - 128;
            auto clip = [](int v) { v >>= 8; return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
            o[4 * x + 0] = clip(c + 516 * d + 128);
            o[4 * x + 1] = clip(c - 100 * d - 208 * e + 128);
            o[4 * x + 2] = clip(c + 409 * e + 128);
            o[4 * x + 3] = 255;
        }
    }
    if (m->vframes++ < 3)
    {
        uint32_t sum = 0;
        for (uint32_t i = 0; i < m->w * m->h; i += 4096) sum += m->bgrx[(size_t)i * 4 + 2] + m->bgrx[(size_t)i * 4 + 1];
        char msg[128];
        snprintf(msg, sizeof msg, "[bink] frame %u %dx%d converted, sample sum %u\n", m->vframes, m->w, m->h, sum);
        fnv_host_log(msg);
    }
}

// Reads ahead until `ahead` video packets are queued. Sound packets met on the way are decoded at once, so the sound
// queue runs about that far ahead of the picture and the mixer (which works ~85 ms ahead of what is heard) never waits.
void read_ahead(Movie* m, size_t ahead)
{
    while (m->vq.size() < ahead && !m->eof)
    {
        AVPacket* pkt = av_packet_alloc();
        if (av_read_frame(m->fmt, pkt) < 0) { av_packet_free(&pkt); m->eof = true; break; }
        if (pkt->stream_index == m->vstream) { m->vq.push_back(pkt); continue; }
        if (pkt->stream_index == m->astream && m->adec && avcodec_send_packet(m->adec, pkt) >= 0)
        {
            AVFrame* fr = av_frame_alloc();
            while (avcodec_receive_frame(m->adec, fr) >= 0) take_audio(m, fr);
            av_frame_free(&fr);
        }
        av_packet_free(&pkt);
    }
}

// decodes the next video frame into bgrx
bool decode_next(Movie* m)
{
    size_t ahead = std::max<size_t>(8, (size_t)(0.5 * m->rate / m->div));
    read_ahead(m, ahead);
    AVFrame* fr = av_frame_alloc();
    bool got = false;
    while (!got)
    {
        int r = avcodec_receive_frame(m->vdec, fr);
        if (r >= 0) { take_video(m, fr); got = true; break; }
        if (m->vq.empty())
        {
            if (!m->eof) { read_ahead(m, 1); if (!m->vq.empty()) continue; }
            avcodec_send_packet(m->vdec, nullptr);            // drain
            if (avcodec_receive_frame(m->vdec, fr) >= 0) { take_video(m, fr); got = true; }
            break;
        }
        AVPacket* pkt = m->vq.front();
        m->vq.pop_front();
        avcodec_send_packet(m->vdec, pkt);
        av_packet_free(&pkt);
    }
    av_frame_free(&fr);
    return got;
}

AVCodecContext* open_decoder(AVStream* st)
{
    const AVCodec* c = avcodec_find_decoder(st->codecpar->codec_id);
    if (!c) return nullptr;
    AVCodecContext* ctx = avcodec_alloc_context3(c);
    if (avcodec_parameters_to_context(ctx, st->codecpar) < 0 || avcodec_open2(ctx, c, nullptr) < 0)
    {
        avcodec_free_context(&ctx);
        return nullptr;
    }
    return ctx;
}

void close_movie(Movie* m)
{
    for (AVPacket* p : m->vq) av_packet_free(&p);
    if (m->vdec) avcodec_free_context(&m->vdec);
    if (m->adec) avcodec_free_context(&m->adec);
    if (m->fmt) avformat_close_input(&m->fmt);
    if (m->guest) fnv_gfree(m->guest);
    delete m;
}
} // namespace

// BinkOpen(name, flags) -> BINK* (0: cannot open; the game then skips the movie)
void pal_bink_open(FnvCpu& s)
{
    std::string path = pal_fs_resolve(gstr(A(0)));
    mlog("[bink] open %s\n", path.c_str());
    Movie* m = new Movie;
    if (avformat_open_input(&m->fmt, path.c_str(), nullptr, nullptr) < 0 || avformat_find_stream_info(m->fmt, nullptr) < 0)
    {
        mlog("[bink] cannot open %s\n", path.c_str());
        close_movie(m);
        RET(0, 2);
    }
    for (unsigned i = 0; i < m->fmt->nb_streams; ++i)
    {
        AVStream* st = m->fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && m->vstream < 0) m->vstream = (int)i;
        else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && m->astream < 0) m->astream = (int)i;
    }
    if (m->vstream < 0 || !(m->vdec = open_decoder(m->fmt->streams[m->vstream])))
    {
        mlog("[bink] %s: no video decoder\n", path.c_str());
        close_movie(m);
        RET(0, 2);
    }
    if (m->astream >= 0 && g_sound) m->adec = open_decoder(m->fmt->streams[m->astream]);
    AVStream* vs = m->fmt->streams[m->vstream];
    m->w = (uint32_t)m->vdec->width;
    m->h = (uint32_t)m->vdec->height;
    AVRational fr = vs->avg_frame_rate.num ? vs->avg_frame_rate : vs->r_frame_rate;
    if (fr.num > 0 && fr.den > 0) { m->rate = (uint32_t)fr.num; m->div = (uint32_t)fr.den; }
    // the Bink demuxer gives the frame count as the stream's duration (in 1/fps units), not nb_frames
    int64_t n = vs->nb_frames > 0 ? vs->nb_frames
              : vs->duration > 0 ? av_rescale_q(vs->duration, vs->time_base, AVRational{(int)m->div, (int)m->rate}) : 0;
    m->frames = n > 0 ? (uint32_t)n : 1;
    m->bgrx.assign((size_t)m->w * m->h * 4, 0);
    m->guest = fnv_galloc(B_SIZE, true);
    M32(m->guest + B_WIDTH) = m->w;
    M32(m->guest + B_HEIGHT) = m->h;
    M32(m->guest + B_FRAMES) = m->frames;
    M32(m->guest + B_FRAMENUM) = 1;
    M32(m->guest + B_RATE) = m->rate;
    M32(m->guest + B_RATEDIV) = m->div;
    char m2[512];
    snprintf(m2, sizeof m2, "[bink] %s: %ux%u, %u frames at %.2f fps, sound %s\n", path.c_str(), m->w, m->h, m->frames,
             (double)m->rate / m->div, m->adec ? "yes" : "no");
    fnv_host_log(m2);
    read_ahead(m, std::max<size_t>(8, (size_t)(0.5 * m->rate / m->div)));   // sound ready before the first frame
    {
        static bool once = [] { pal_sound_add_source(movie_mix); return true; }();
        (void)once;
        std::lock_guard<std::mutex> lk(g_mx);
        g_movies[m->guest] = m;
    }
    RET(m->guest, 2);
}

// BinkDoFrame(bink): decodes the current frame
void pal_bink_do_frame(FnvCpu& s)
{
    Movie* m = movie(A(0));
    if (m)
    {
        if (!m->start) m->start = now_s();
        if (decode_next(m)) rvk_movie_frame(m->bgrx.data(), m->w, m->h);   // the renderer draws it (see renderer_vk.h)
    }
    RET(0, 1);
}

// BinkWait(bink): nonzero while it is too early for the current frame
void pal_bink_wait(FnvCpu& s)
{
    Movie* m = movie(A(0));
    if (!m) RET(0, 1);
    if (m->paused_at) RET(1, 1);
    if (!m->start) RET(0, 1);
    uint32_t n = M32(m->guest + B_FRAMENUM);
    double due = m->start + (double)(n - 1) * m->div / m->rate;
    RET(now_s() < due ? 1 : 0, 1);
}

// BinkNextFrame(bink)
void pal_bink_next_frame(FnvCpu& s)
{
    Movie* m = movie(A(0));
    if (m)
    {
        uint32_t n = M32(m->guest + B_FRAMENUM);
        M32(m->guest + B_LASTFRAMENUM) = n;
        if (n < m->frames) M32(m->guest + B_FRAMENUM) = n + 1;
    }
    RET(0, 1);
}

// BinkCopyToBufferRect(bink, dest, pitch, destheight, destx, desty, srcx, srcy, srcw, srch, flags): 0 = copied
void pal_bink_copy_rect(FnvCpu& s)
{
    Movie* m = movie(A(0));
    if (!m || !A(1)) RET(1, 11);
    uint32_t dest = A(1), pitch = A(2), dx = A(4), dy = A(5), sx = A(6), sy = A(7), sw = A(8), sh = A(9);
    if (sx >= m->w || sy >= m->h) RET(0, 11);
    sw = std::min(sw, m->w - sx);
    sh = std::min(sh, m->h - sy);
    for (uint32_t y = 0; y < sh; ++y)
        memcpy(gbuf(dest + (dy + y) * pitch + dx * 4), &m->bgrx[((size_t)(sy + y) * m->w + sx) * 4], (size_t)sw * 4);
    RET(0, 11);
}

// BinkPause(bink, pause): the clock and the sound stop while paused
void pal_bink_pause(FnvCpu& s)
{
    Movie* m = movie(A(0));
    if (m)
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (A(1) && !m->paused_at) m->paused_at = now_s();
        else if (!A(1) && m->paused_at)
        {
            if (m->start) m->start += now_s() - m->paused_at;
            m->paused_at = 0;
        }
    }
    RET(0, 2);
}

// BinkClose(bink)
void pal_bink_close(FnvCpu& s)
{
    Movie* m = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_movies.find(A(0));
        if (it != g_movies.end()) { m = it->second; g_movies.erase(it); }
    }
    if (m) { rvk_movie_frame(nullptr, 0, 0); close_movie(m); }
    RET(0, 1);
}

void pal_bink_set_sound_system(FnvCpu& s) { g_sound = true; RET(1, 2); }
void pal_bink_open_direct_sound(FnvCpu& s) { RET(1, 1); }
#endif
