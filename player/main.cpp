// player.cpp - minimal FFmpeg video player for Windows (Win32 + waveOut)
//
// Features:
//   * prints media info (container, duration, codecs, resolution, fps, audio)
//   * /night (or --night): re-encodes through ffmpeg.exe with
//        [0:v]setpts=PTS/1.35[v]
//        [0:a]asetrate=<sampleRate>*1.35,aresample=<sampleRate>[a]
//        -c:v libx264 -crf 18 -preset fast -c:a aac -b:a 192k
//     then plays the result
//   * decodes video frames and presents them in a Win32 window
//   * decodes audio, resamples it, and plays it through waveOut
//
// Build with build.bat (MSVC).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE
#define _UNICODE

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace {

constexpr double kNightSpeed = 1.35;

std::string avErr(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, buf, sizeof(buf));
    return buf;
}

std::string toUtf8(const std::wstring& src) {
    if (src.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, src.c_str(), (int)src.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, src.c_str(), (int)src.size(),
                        out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring exeDir() {
    wchar_t path[MAX_PATH * 4] = {};
    GetModuleFileNameW(nullptr, path, (DWORD)std::size(path));
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash) *slash = 0;
    return path;
}

bool fileExists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring findFfmpegExe() {
    // 1) explicit override
    wchar_t buf[32768] = {};
    DWORD n = GetEnvironmentVariableW(L"FFMPEG_EXE", buf, (DWORD)std::size(buf));
    if (n > 0 && n < std::size(buf) && fileExists(buf)) return buf;

    // 2) next to the player / up a few levels (build\ -> player\ -> project\)
    const std::wstring dir = exeDir();
    const wchar_t* rel[] = {
        L"\\ffmpeg\\bin\\ffmpeg.exe",
        L"\\..\\ffmpeg\\bin\\ffmpeg.exe",
        L"\\..\\..\\ffmpeg\\bin\\ffmpeg.exe",
        L"\\..\\..\\..\\ffmpeg\\bin\\ffmpeg.exe",
    };
    for (const wchar_t* r : rel) {
        std::wstring cand = dir + r;
        if (fileExists(cand)) return cand;
    }

    // 3) PATH
    wchar_t found[32768] = {};
    if (SearchPathW(nullptr, L"ffmpeg.exe", nullptr, (DWORD)std::size(found),
                    found, nullptr)) {
        return found;
    }
    return {};
}

struct Probe {
    bool ok = false;
    bool hasAudio = false;
    int sampleRate = 0;
    int width = 0;
    int height = 0;
    std::string formatName;
    double duration = 0.0;
};

void printInfo(AVFormatContext* fmt) {
    printf("File:     %s\n", fmt->url ? fmt->url : "?");
    printf("Format:   %s\n", fmt->iformat && fmt->iformat->long_name
                                 ? fmt->iformat->long_name
                                 : (fmt->iformat ? fmt->iformat->name : "?"));
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
        printf("Duration: %.3f s\n", (double)fmt->duration / AV_TIME_BASE);
    if (fmt->bit_rate > 0)
        printf("Bitrate:  %.1f kb/s\n", (double)fmt->bit_rate / 1000.0);

    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVStream* st = fmt->streams[i];
        AVCodecParameters* cp = st->codecpar;
        const char* codec = avcodec_get_name(cp->codec_id);

        if (cp->codec_type == AVMEDIA_TYPE_VIDEO) {
            AVRational fr = st->avg_frame_rate;
            if (fr.num == 0 || fr.den == 0) fr = st->r_frame_rate;
            const char* pix = av_get_pix_fmt_name((AVPixelFormat)cp->format);
            printf("Video #%u: %s, %dx%d, %s, %.3f fps\n", i, codec,
                   cp->width, cp->height, pix ? pix : "?", av_q2d(fr));
        } else if (cp->codec_type == AVMEDIA_TYPE_AUDIO) {
            printf("Audio #%u: %s, %d Hz, %d ch, %s\n", i, codec,
                   cp->sample_rate, cp->ch_layout.nb_channels,
                   av_get_sample_fmt_name((AVSampleFormat)cp->format));
        } else {
            printf("Stream #%u: %s (%s)\n", i,
                   cp->codec_type == AVMEDIA_TYPE_SUBTITLE ? "subtitle" : "other",
                   codec);
        }
    }
    fflush(stdout);
}

Probe probeFile(const std::string& path) {
    Probe p;
    AVFormatContext* fmt = nullptr;
    int ret = avformat_open_input(&fmt, path.c_str(), nullptr, nullptr);
    if (ret < 0) {
        fprintf(stderr, "error: cannot open '%s': %s\n", path.c_str(),
                avErr(ret).c_str());
        return p;
    }
    ret = avformat_find_stream_info(fmt, nullptr);
    if (ret < 0) {
        fprintf(stderr, "error: cannot read stream info: %s\n", avErr(ret).c_str());
        avformat_close_input(&fmt);
        return p;
    }

    printInfo(fmt);

    p.ok = true;
    p.formatName = fmt->iformat ? fmt->iformat->name : "";
    if (fmt->duration != AV_NOPTS_VALUE)
        p.duration = (double)fmt->duration / AV_TIME_BASE;

    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVCodecParameters* cp = fmt->streams[i]->codecpar;
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO && p.width == 0) {
            p.width = cp->width;
            p.height = cp->height;
        } else if (cp->codec_type == AVMEDIA_TYPE_AUDIO && !p.hasAudio) {
            p.hasAudio = true;
            p.sampleRate = cp->sample_rate;
        }
    }

    avformat_close_input(&fmt);
    return p;
}

// Runs ffmpeg.exe to produce the /night version. Returns temp path or empty.
std::wstring applyNightEffect(const std::wstring& input, const Probe& info,
                              std::wstring& ffmpegPathOut) {
    ffmpegPathOut = findFfmpegExe();
    if (ffmpegPathOut.empty()) {
        fprintf(stderr,
                "error: /night needs ffmpeg.exe. Put it in PATH, set FFMPEG_EXE, "
                "or place it at <project>\\ffmpeg\\bin\\ffmpeg.exe.\n");
        return {};
    }

    wchar_t tmpDir[MAX_PATH] = {};
    GetTempPathW((DWORD)std::size(tmpDir), tmpDir);
    std::wstring out = std::wstring(tmpDir) + L"ffmpeg_player_night_" +
                       std::to_wstring(GetCurrentProcessId()) + L".mp4";

    wchar_t speed[32];
    swprintf(speed, std::size(speed), L"%.4g", kNightSpeed);

    std::wstring filter = L"[0:v]setpts=PTS/" + std::wstring(speed) + L"[v]";
    const bool withAudio = info.hasAudio && info.sampleRate > 0;
    if (withAudio) {
        filter += L";[0:a]asetrate=" + std::to_wstring(info.sampleRate) +
                  L"*" + speed + L",aresample=" +
                  std::to_wstring(info.sampleRate) + L"[a]";
    }

    std::wstring cmd = L"\"" + ffmpegPathOut + L"\" -hide_banner -y -i \"" +
                       input + L"\" -filter_complex \"" + filter + L"\" -map \"[v]\" ";
    if (withAudio) cmd += L"-map \"[a]\" ";
    cmd += L"-c:v libx264 -crf 18 -preset fast ";
    if (withAudio) cmd += L"-c:a aac -b:a 192k ";
    cmd += L"\"" + out + L"\"";

    printf("\n/night: applying effect at speed %.2f (audio %d Hz)\n", kNightSpeed,
           withAudio ? info.sampleRate : 0);
    fflush(stdout);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmd;  // CreateProcessW wants a writable buffer
    if (!CreateProcessW(ffmpegPathOut.c_str(), mutableCmd.data(), nullptr, nullptr,
                        TRUE, 0, nullptr, nullptr, &si, &pi)) {
        fprintf(stderr, "error: failed to start ffmpeg (Win32 error %lu)\n",
                GetLastError());
        return {};
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (code != 0) {
        fprintf(stderr, "error: ffmpeg failed with exit code %lu\n", code);
        DeleteFileW(out.c_str());
        return {};
    }
    printf("/night: done -> %ls\n\n", out.c_str());
    fflush(stdout);
    return out;
}

struct QueuedFrame {
    AVFrame* frame = nullptr;
    double pts = 0.0;
};

class Player {
public:
    Player(HWND hwnd, const std::string& path) : hwnd_(hwnd), path_(path) {}
    ~Player() { cleanup(); }

    bool open();
    void attach(HWND hwnd) { hwnd_ = hwnd; }
    void start();
    void stopAndJoin();
    void cleanup();
    double elapsedAudioSeconds() const { return audioFedSec_; }
    uint64_t framesShown() const { return framesShown_; }

    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);

private:
    void run();
    void decodeVideoPacket(const AVPacket* pkt);
    void receiveVideoFrames();
    void decodeAudioPacket(const AVPacket* pkt);
    void receiveAudioFrames();
    void feedAudioFrame(AVFrame* frame);
    bool writeChunk(const int16_t* samples, int count);
    void padAndFlushAudio();
    bool audioQueueDrained() const;
    double clockNow();
    void displayDue(double now, bool force = false);
    void showFrame(AVFrame* frame);
    bool setupAudio();
    void closeAudio();

    HWND hwnd_ = nullptr;
    std::string path_;
    std::atomic<bool> stop_{false};
    std::thread thread_;

    AVFormatContext* fmt_ = nullptr;
    int vStream_ = -1;
    int aStream_ = -1;
    AVCodecContext* vdec_ = nullptr;
    AVCodecContext* adec_ = nullptr;
    AVRational vtb_{0, 1};
    AVRational atb_{0, 1};

    int vw_ = 0, vh_ = 0;
    double fps_ = 30.0;
    SwsContext* sws_ = nullptr;

    std::mutex imgMutex_;
    std::vector<uint8_t> img_;
    int imgW_ = 0, imgH_ = 0;
    uint64_t framesShown_ = 0;

    // Cached offscreen buffer for flicker-free presentation (protected by gdiMutex_).
    std::mutex gdiMutex_;
    HDC memDC_ = nullptr;
    HBITMAP memBmp_ = nullptr;
    HGDIOBJ memOldBmp_ = nullptr;
    int memW_ = 0, memH_ = 0;

    std::deque<QueuedFrame> queue_;
    double lastQueuedPts_ = 0.0;

    bool hasAudio_ = false;
    int outRate_ = 0;
    SwrContext* swr_ = nullptr;
    HWAVEOUT hwo_ = nullptr;
    HANDLE bufEvent_ = nullptr;
    static constexpr int kNumBuf = 4;
    WAVEHDR hdr_[kNumBuf]{};
    std::vector<uint8_t> abuf_[kNumBuf];
    bool everQueued_[kNumBuf]{};
    int chunkSamples_ = 0;
    std::vector<int16_t> staging_;
    double audioOrigin_ = 0.0;
    bool audioStarted_ = false;
    double audioFedSec_ = 0.0;
    std::vector<uint8_t> conv_;

    LARGE_INTEGER qpf_{};
    LARGE_INTEGER qpStart_{};
};

bool Player::open() {
    int ret = avformat_open_input(&fmt_, path_.c_str(), nullptr, nullptr);
    if (ret < 0) {
        fprintf(stderr, "error: cannot open '%s': %s\n", path_.c_str(),
                avErr(ret).c_str());
        return false;
    }
    ret = avformat_find_stream_info(fmt_, nullptr);
    if (ret < 0) {
        fprintf(stderr, "error: cannot read stream info: %s\n", avErr(ret).c_str());
        return false;
    }

    vStream_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vStream_ < 0) {
        fprintf(stderr, "error: no video stream found\n");
        return false;
    }

    AVStream* vs = fmt_->streams[vStream_];
    const AVCodec* vcodec = avcodec_find_decoder(vs->codecpar->codec_id);
    if (!vcodec) {
        fprintf(stderr, "error: no decoder for video codec %s\n",
                avcodec_get_name(vs->codecpar->codec_id));
        return false;
    }
    vdec_ = avcodec_alloc_context3(vcodec);
    avcodec_parameters_to_context(vdec_, vs->codecpar);
    vdec_->pkt_timebase = vs->time_base;
    ret = avcodec_open2(vdec_, vcodec, nullptr);
    if (ret < 0) {
        fprintf(stderr, "error: cannot open video decoder: %s\n", avErr(ret).c_str());
        return false;
    }

    vtb_ = vs->time_base;
    vw_ = vdec_->width;
    vh_ = vdec_->height;
    AVRational fr = vs->avg_frame_rate;
    if (fr.num == 0 || fr.den == 0) fr = vs->r_frame_rate;
    fps_ = av_q2d(fr);
    if (!(fps_ > 0.0) || fps_ > 1000.0) fps_ = 30.0;

    sws_ = sws_getContext(vw_, vh_, vdec_->pix_fmt, vw_, vh_, AV_PIX_FMT_BGRA,
                          SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_) {
        fprintf(stderr, "error: cannot create scaler\n");
        return false;
    }
    img_.assign((size_t)vw_ * vh_ * 4, 0);

    aStream_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (aStream_ >= 0) {
        AVStream* as = fmt_->streams[aStream_];
        const AVCodec* acodec = avcodec_find_decoder(as->codecpar->codec_id);
        if (acodec) {
            adec_ = avcodec_alloc_context3(acodec);
            avcodec_parameters_to_context(adec_, as->codecpar);
            adec_->pkt_timebase = as->time_base;
            ret = avcodec_open2(adec_, acodec, nullptr);
            if (ret < 0) {
                fprintf(stderr, "warning: cannot open audio decoder: %s\n",
                        avErr(ret).c_str());
                avcodec_free_context(&adec_);
            } else {
                atb_ = as->time_base;
                if (!setupAudio()) closeAudio();
            }
        }
    }
    return true;
}

bool Player::setupAudio() {
    outRate_ = adec_->sample_rate;
    if (outRate_ < 8000 || outRate_ > 192000) outRate_ = 48000;

    AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
    int ret = swr_alloc_set_opts2(&swr_, &outLayout, AV_SAMPLE_FMT_S16, outRate_,
                                  &adec_->ch_layout, adec_->sample_fmt,
                                  adec_->sample_rate, 0, nullptr);
    if (ret < 0 || !swr_ || swr_init(swr_) < 0) {
        fprintf(stderr, "warning: cannot init audio resampler\n");
        return false;
    }

    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = (DWORD)outRate_;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = wfx.nChannels * wfx.wBitsPerSample / 8;
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize = 0;

    bufEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!bufEvent_) return false;

    MMRESULT mr = waveOutOpen(&hwo_, WAVE_MAPPER, &wfx, (DWORD_PTR)bufEvent_, 0,
                              CALLBACK_EVENT);
    if (mr != MMSYSERR_NOERROR) {
        fprintf(stderr,
                "warning: audio device unavailable (mmresult %u); "
                "playing video without sound\n",
                (unsigned)mr);
        CloseHandle(bufEvent_);
        bufEvent_ = nullptr;
        return false;
    }

    chunkSamples_ = outRate_ / 10;  // 100 ms chunks
    const int chunkBytes = chunkSamples_ * 4;
    staging_.reserve(chunkSamples_ * 2);
    for (int i = 0; i < kNumBuf; ++i) {
        abuf_[i].resize(chunkBytes);
        std::memset(&hdr_[i], 0, sizeof(hdr_[i]));
        hdr_[i].lpData = (LPSTR)abuf_[i].data();
        hdr_[i].dwBufferLength = chunkBytes;
        waveOutPrepareHeader(hwo_, &hdr_[i], sizeof(hdr_[i]));
    }
    hasAudio_ = true;
    printf("Audio output: %d Hz, stereo, 16-bit PCM\n", outRate_);
    return true;
}

void Player::closeAudio() {
    if (hwo_) {
        waveOutReset(hwo_);
        for (int i = 0; i < kNumBuf; ++i)
            waveOutUnprepareHeader(hwo_, &hdr_[i], sizeof(hdr_[i]));
        waveOutClose(hwo_);
        hwo_ = nullptr;
    }
    if (bufEvent_) {
        CloseHandle(bufEvent_);
        bufEvent_ = nullptr;
    }
    if (swr_) {
        swr_free(&swr_);
        swr_ = nullptr;
    }
    hasAudio_ = false;
}

void Player::start() {
    QueryPerformanceFrequency(&qpf_);
    QueryPerformanceCounter(&qpStart_);
    thread_ = std::thread([this] { run(); });
}

void Player::stopAndJoin() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

void Player::cleanup() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    closeAudio();
    for (auto& q : queue_) av_frame_free(&q.frame);
    queue_.clear();
    {
        std::lock_guard<std::mutex> lock(gdiMutex_);
        if (memDC_ && memOldBmp_) {
            SelectObject(memDC_, memOldBmp_);
            memOldBmp_ = nullptr;
        }
        if (memBmp_) {
            DeleteObject(memBmp_);
            memBmp_ = nullptr;
        }
        if (memDC_) {
            DeleteDC(memDC_);
            memDC_ = nullptr;
        }
    }
    if (sws_) {
        sws_freeContext(sws_);
        sws_ = nullptr;
    }
    avcodec_free_context(&vdec_);
    avcodec_free_context(&adec_);
    if (fmt_) avformat_close_input(&fmt_);
}

void Player::decodeVideoPacket(const AVPacket* pkt) {
    int ret = avcodec_send_packet(vdec_, pkt);
    if (ret == AVERROR(EAGAIN)) {
        receiveVideoFrames();
        ret = avcodec_send_packet(vdec_, pkt);
    }
    if (ret < 0 && ret != AVERROR_EOF) return;
    receiveVideoFrames();
}

void Player::receiveVideoFrames() {
    AVFrame* frame = av_frame_alloc();
    if (!frame) return;
    for (;;) {
        int ret = avcodec_receive_frame(vdec_, frame);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
        if (ret < 0) break;

        double pts;
        if (frame->pts != AV_NOPTS_VALUE) {
            pts = frame->pts * av_q2d(vtb_);
        } else {
            pts = lastQueuedPts_ + 1.0 / fps_;
        }
        if (pts < lastQueuedPts_ - 0.5) pts = lastQueuedPts_;  // bogus timestamps
        lastQueuedPts_ = pts;

        AVFrame* clone = av_frame_clone(frame);
        if (clone) queue_.push_back({clone, pts});
        av_frame_unref(frame);

        // Keep memory bounded; if the demuxer fed us far ahead, show early.
        if (queue_.size() > 45) {
            QueuedFrame q = queue_.front();
            queue_.pop_front();
            showFrame(q.frame);
            av_frame_free(&q.frame);
        }
    }
    av_frame_free(&frame);
}

void Player::decodeAudioPacket(const AVPacket* pkt) {
    if (!hasAudio_ || !adec_) return;
    int ret = avcodec_send_packet(adec_, pkt);
    if (ret == AVERROR(EAGAIN)) {
        receiveAudioFrames();
        ret = avcodec_send_packet(adec_, pkt);
    }
    if (ret < 0 && ret != AVERROR_EOF) return;
    receiveAudioFrames();
}

void Player::receiveAudioFrames() {
    if (!hasAudio_ || !adec_) return;
    AVFrame* frame = av_frame_alloc();
    if (!frame) return;
    for (;;) {
        int ret = avcodec_receive_frame(adec_, frame);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
        if (ret < 0) break;
        feedAudioFrame(frame);
        av_frame_unref(frame);
    }
    av_frame_free(&frame);
}

void Player::feedAudioFrame(AVFrame* frame) {
    int maxOut = swr_get_out_samples(swr_, frame->nb_samples);
    if (maxOut <= 0) return;
    conv_.resize((size_t)maxOut * 4);

    uint8_t* out[1] = {conv_.data()};
    int got = swr_convert(swr_, out, maxOut,
                          (const uint8_t* const*)frame->extended_data,
                          frame->nb_samples);
    if (got <= 0) return;

    if (!audioStarted_) {
        audioOrigin_ =
            (frame->pts != AV_NOPTS_VALUE) ? frame->pts * av_q2d(atb_) : 0.0;
        audioStarted_ = true;
    }

    const int16_t* src = (const int16_t*)conv_.data();
    staging_.insert(staging_.end(), src, src + (size_t)got * 2);

    while ((int)staging_.size() >= chunkSamples_ * 2) {
        if (!writeChunk(staging_.data(), chunkSamples_)) return;
        staging_.erase(staging_.begin(), staging_.begin() + chunkSamples_ * 2);
        audioFedSec_ += (double)chunkSamples_ / outRate_;
    }
}

bool Player::writeChunk(const int16_t* samples, int count) {
    const int bytes = count * 4;
    for (;;) {
        if (stop_) return false;
        int idx = -1;
        for (int i = 0; i < kNumBuf; ++i) {
            if (!everQueued_[i] || (hdr_[i].dwFlags & WHDR_DONE)) {
                idx = i;
                break;
            }
        }
        if (idx >= 0) {
            std::memcpy(abuf_[idx].data(), samples, bytes);
            hdr_[idx].dwBufferLength = bytes;
            hdr_[idx].dwFlags &= ~WHDR_DONE;
            if (waveOutWrite(hwo_, &hdr_[idx], sizeof(WAVEHDR)) !=
                MMSYSERR_NOERROR) {
                return false;
            }
            everQueued_[idx] = true;
            return true;
        }
        WaitForSingleObject(bufEvent_, 5);
    }
}

void Player::padAndFlushAudio() {
    if (!hasAudio_ || !hwo_) return;
    if (!staging_.empty()) {
        staging_.resize((size_t)chunkSamples_ * 2, 0);
        if (writeChunk(staging_.data(), chunkSamples_))
            audioFedSec_ += (double)chunkSamples_ / outRate_;
        staging_.clear();
    }
}

bool Player::audioQueueDrained() const {
    if (!hasAudio_ || !hwo_) return true;
    if (!staging_.empty()) return false;
    for (int i = 0; i < kNumBuf; ++i) {
        if (everQueued_[i] && !(hdr_[i].dwFlags & WHDR_DONE)) return false;
    }
    return true;
}

double Player::clockNow() {
    if (hasAudio_ && hwo_) {
        MMTIME tm{};
        tm.wType = TIME_SAMPLES;
        if (waveOutGetPosition(hwo_, &tm, sizeof(tm)) == MMSYSERR_NOERROR &&
            tm.wType == TIME_SAMPLES) {
            return audioOrigin_ + (double)tm.u.sample / outRate_;
        }
        return audioOrigin_;
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)(now.QuadPart - qpStart_.QuadPart) / (double)qpf_.QuadPart;
}

void Player::showFrame(AVFrame* frame) {
    if (!sws_ || img_.empty()) return;
    {
        std::lock_guard<std::mutex> lock(imgMutex_);
        uint8_t* dst[4] = {img_.data(), nullptr, nullptr, nullptr};
        int dstLinesize[4] = {vw_ * 4, 0, 0, 0};
        sws_scale(sws_, frame->data, frame->linesize, 0, vh_, dst, dstLinesize);
        imgW_ = vw_;
        imgH_ = vh_;
    }
    ++framesShown_;
    // Only ask the UI thread to repaint; never paint from this thread.
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void Player::displayDue(double now, bool force) {
    while (!queue_.empty()) {
        if (!force && queue_.front().pts > now + 0.001) break;
        QueuedFrame q = queue_.front();
        queue_.pop_front();
        showFrame(q.frame);
        av_frame_free(&q.frame);
    }
}

void Player::run() {
    QueryPerformanceCounter(&qpStart_);  // clock origin for video-only files

    AVPacket* pkt = av_packet_alloc();
    const DWORD t0 = GetTickCount();

    while (!stop_ && pkt) {
        displayDue(clockNow());

        int ret = av_read_frame(fmt_, pkt);
        if (ret == AVERROR_EOF) break;
        if (ret < 0) {
            if (ret != AVERROR(EAGAIN)) {
                fprintf(stderr, "\nwarning: read error: %s\n", avErr(ret).c_str());
                break;
            }
            Sleep(1);
            continue;
        }

        if (pkt->stream_index == vStream_) {
            decodeVideoPacket(pkt);
        } else if (pkt->stream_index == aStream_) {
            decodeAudioPacket(pkt);
        }
        av_packet_unref(pkt);

        // Sanity guard against stalling on broken timestamps.
        if (GetTickCount() - t0 > 1000ull * 60 * 60) break;
    }
    av_packet_free(&pkt);

    // Flush decoders.
    if (vdec_) {
        avcodec_send_packet(vdec_, nullptr);
        receiveVideoFrames();
    }
    if (adec_ && hasAudio_) {
        avcodec_send_packet(adec_, nullptr);
        receiveAudioFrames();
    }
    padAndFlushAudio();

    // Drain: keep presenting frames until audio finished and queue is empty.
    const DWORD drainStart = GetTickCount();
    for (;;) {
        if (stop_) break;
        displayDue(clockNow());
        if (queue_.empty() && audioQueueDrained()) break;
        if (GetTickCount() - drainStart > 10000) break;
        Sleep(3);
    }
    // Anything left (e.g. video longer than audio) is shown now.
    while (!stop_ && !queue_.empty()) displayDue(clockNow(), true);

    printf("Playback finished: %llu frames shown, %.2f s audio played\n",
           (unsigned long long)framesShown_, audioFedSec_);
    fflush(stdout);
}

LRESULT CALLBACK Player::wndProc(HWND hwnd, UINT msg, WPARAM wParam,
                                 LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_DPICHANGED: {
        RECT* prc = reinterpret_cast<RECT*>(lParam);
        SetWindowPos(hwnd, nullptr, prc->left, prc->top, prc->right - prc->left,
                     prc->bottom - prc->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        const int cw = rc.right - rc.left;
        const int ch = rc.bottom - rc.top;

        Player* self = reinterpret_cast<Player*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));

        if (!self || cw <= 0 || ch <= 0) {
            FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
            EndPaint(hwnd, &ps);
            return 0;
        }

        std::lock_guard<std::mutex> gdiLock(self->gdiMutex_);

        // Compose the client area in a cached offscreen bitmap.
        // Allocate with hysteresis (only grow or if invalid) to prevent resize churn.
        if (!self->memDC_ || !self->memBmp_ || self->memW_ < cw ||
            self->memH_ < ch) {
            if (self->memDC_ && self->memOldBmp_) {
                SelectObject(self->memDC_, self->memOldBmp_);
                self->memOldBmp_ = nullptr;
            }
            if (self->memBmp_) {
                DeleteObject(self->memBmp_);
                self->memBmp_ = nullptr;
            }
            if (self->memDC_) {
                DeleteDC(self->memDC_);
                self->memDC_ = nullptr;
            }
            const int allocW = std::max(cw, 1920);
            const int allocH = std::max(ch, 1080);
            self->memDC_ = CreateCompatibleDC(hdc);
            self->memBmp_ = CreateCompatibleBitmap(hdc, allocW, allocH);
            if (self->memDC_ && self->memBmp_) {
                self->memOldBmp_ = SelectObject(self->memDC_, self->memBmp_);
                self->memW_ = allocW;
                self->memH_ = allocH;
            } else {
                if (self->memBmp_) {
                    DeleteObject(self->memBmp_);
                    self->memBmp_ = nullptr;
                }
                if (self->memDC_) {
                    DeleteDC(self->memDC_);
                    self->memDC_ = nullptr;
                }
                FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
                EndPaint(hwnd, &ps);
                return 0;
            }
        }

        HDC mem = self->memDC_;
        // Fill only the active client rect portion of the larger allocation.
        RECT activeRc = {0, 0, cw, ch};
        FillRect(mem, &activeRc, (HBRUSH)GetStockObject(BLACK_BRUSH));

        {
            std::lock_guard<std::mutex> lock(self->imgMutex_);
            if (self->imgW_ > 0 && self->imgH_ > 0 && !self->img_.empty()) {
                const double srcAspect = (double)self->imgW_ / self->imgH_;
                const double dstAspect = (double)cw / ch;
                int dw, dh;
                if (dstAspect > srcAspect) {
                    dh = ch;
                    dw = (int)(ch * srcAspect + 0.5);
                } else {
                    dw = cw;
                    dh = (int)(cw / srcAspect + 0.5);
                }
                const int dx = (cw - dw) / 2;
                const int dy = (ch - dh) / 2;

                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = self->imgW_;
                bmi.bmiHeader.biHeight = -self->imgH_;  // top-down
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;

                SetStretchBltMode(mem, HALFTONE);
                SetBrushOrgEx(mem, 0, 0, nullptr);
                StretchDIBits(mem, dx, dy, dw, dh, 0, 0, self->imgW_,
                              self->imgH_, self->img_.data(), &bmi,
                              DIB_RGB_COLORS, SRCCOPY);
            }
        }

        BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_DESTROY: {
        Player* self = reinterpret_cast<Player*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self) self->stop_ = true;
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void usage() {
    printf(
        "Usage: player.exe [--night] [--auto-close SECONDS] <video-file>\n"
        "  /night, --night    speed up 1.35x with pitch shift (re-encodes via "
        "ffmpeg.exe)\n"
        "  --auto-close N     close the window automatically after N seconds\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);

    bool night = false;
    double autoClose = 0.0;
    std::wstring input;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--night" || a == L"/night") {
            night = true;
        } else if (a == L"--auto-close" && i + 1 < argc) {
            autoClose = _wtof(argv[++i]);
        } else if (a == L"--help" || a == L"-h" || a == L"/?" ) {
            usage();
            return 0;
        } else if (input.empty()) {
            input = a;
        }
    }

    if (input.empty()) {
        usage();
        return 1;
    }

    if (!fileExists(input)) {
        fprintf(stderr, "error: file not found: %ls\n", input.c_str());
        return 1;
    }

    std::wstring playbackPath = input;
    std::wstring tempFile;
    bool tempCreated = false;

    // 1) video info
    Probe info = probeFile(toUtf8(input));
    if (!info.ok) return 1;

    // 2) optional /night effect
    if (night) {
        std::wstring ffmpegPath;
        std::wstring out = applyNightEffect(input, info, ffmpegPath);
        if (out.empty()) return 1;
        playbackPath = out;
        tempFile = out;
        tempCreated = true;
    }

    // 3) window + playback
    Player player(nullptr, toUtf8(playbackPath));
    if (!player.open()) return 1;

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    const wchar_t* kClass = L"FFmpegPlayerWindow";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = Player::wndProc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = kClass;
    if (!RegisterClassExW(&wc)) {
        fprintf(stderr, "error: RegisterClassEx failed (%lu)\n", GetLastError());
        return 1;
    }

    int winW = info.width > 0 ? info.width : 1280;
    int winH = info.height > 0 ? info.height : 720;
    const int maxW = 1280, maxH = 800;
    if (winW > maxW || winH > maxH) {
        double s = std::min((double)maxW / winW, (double)maxH / winH);
        winW = (int)(winW * s);
        winH = (int)(winH * s);
    }
    RECT rc{0, 0, winW, winH};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);

    std::wstring title = input + (night ? L"  [night]" : L"") + L"  -  FFmpeg Player";
    HWND hwnd = CreateWindowExW(0, kClass, title.c_str(),
                                WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT,
                                CW_USEDEFAULT, rc.right - rc.left,
                                rc.bottom - rc.top, nullptr, nullptr, hinst,
                                nullptr);
    if (!hwnd) {
        fprintf(stderr, "error: CreateWindowEx failed (%lu)\n", GetLastError());
        return 1;
    }

    player.attach(hwnd);

    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)&player);
    ShowWindow(hwnd, SW_SHOW);

    player.start();

    if (autoClose > 0.0)
        SetTimer(hwnd, 1, (UINT)(autoClose * 1000.0), nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_TIMER && msg.hwnd == hwnd) {
            DestroyWindow(hwnd);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    player.stopAndJoin();
    player.cleanup();

    if (tempCreated) {
        DeleteFileW(tempFile.c_str());
    }
    return 0;
}
