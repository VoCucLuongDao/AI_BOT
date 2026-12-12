/**
 * @file audio_stream_player.cc
 * @brief Implementation of the base audio stream player.
 *
 * Supports both HTTP streams and SD card files via virtual SourceDataLoop().
 * Handles MP3/AAC/FLAC decoding and WAV raw PCM passthrough.
 */

#include "audio_stream_player.h"
#include "board.h"
#include "audio/audio_codec.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <string>
#include <functional>
#include <algorithm>
#include <cmath>

/* Cau hinh rieng cho AAC: VOV phat AAC+ (HE-AAC, icy-br 40-48 kbps,
 * SBR 48 kHz). Mac dinh esp_aac_dec chay aac_plus_enable = false -> SBR bi bo
 * qua, giai ma ra nua toc do / nghe nhu tua cham. Bat AAC+ cho moi luong AAC
 * la vo hai voi AAC-LC (decoder chi dung SBR khi bitstream co extension). */
#include "decoder/impl/esp_aac_dec.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char* TAG = "AudioStreamPlayer";

/* ================================================================== */
/*  Constructor / Destructor                                          */
/* ================================================================== */

AudioStreamPlayer::AudioStreamPlayer()
    : wav_info_{},
      is_playing_(false),
      is_source_active_(false),
      is_paused_(false),
      display_mode_(DISPLAY_MODE_SPECTRUM),
      volume_factor_(AUDIO_DEFAULT_VOLUME),
      source_task_handle_(nullptr),
#if AUDIO_STREAM_STATIC_TASK_CREATION == 1
      source_task_buffer_(nullptr),
      source_task_stack_(nullptr),
#endif
      play_task_handle_(nullptr),
#if AUDIO_STREAM_STATIC_TASK_CREATION == 1
      play_task_buffer_(nullptr),
      play_task_stack_(nullptr),
#endif
      pause_sem_(nullptr),
      buffer_mutex_(nullptr),
      buffer_data_sem_(nullptr),
      buffer_space_sem_(nullptr),
      buffer_size_(0),
      decoder_(nullptr),
      dec_info_{},
      decoder_initialized_(false),
      dec_info_ready_(false),
      decoder_type_(AudioDecoderType::MP3),
      pcm_out_buffer_(nullptr),
      pcm_out_buffer_size_(0),
      input_buffer_(nullptr),
      input_bytes_left_(0),
      current_play_time_ms_(0),
      total_frames_decoded_(0)
{
    buffer_mutex_     = xSemaphoreCreateMutex();
    buffer_data_sem_  = xSemaphoreCreateCounting(128, 0);
    buffer_space_sem_ = xSemaphoreCreateCounting(128, 128);
    pause_sem_        = xSemaphoreCreateBinary();
}

AudioStreamPlayer::~AudioStreamPlayer()
{
    ESP_LOGI(TAG, "Destroying AudioStreamPlayer");
    StopStream();

    if (buffer_mutex_)     vSemaphoreDelete(buffer_mutex_);
    if (buffer_data_sem_)  vSemaphoreDelete(buffer_data_sem_);
    if (buffer_space_sem_) vSemaphoreDelete(buffer_space_sem_);
    if (pause_sem_)        vSemaphoreDelete(pause_sem_);
}

/* ================================================================== */
/*  Public: StartStream / StopStream                                  */
/* ================================================================== */

bool AudioStreamPlayer::StartStream(const std::string& source, AudioDecoderType type)
{
    if (source.empty()) {
        ESP_LOGE(TAG, "Stream source is empty");
        return false;
    }

    ESP_LOGI(TAG, "StartStream: source=%s, type=%d", source.c_str(), (int)type);

    /* Stop previous session */
    StopStream();

    /* Task cu co the van dang block trong http->Read/Open (toi da ~timeout
     * HttpClient). Chi tao task moi khi handle da clear: neu tao chong len
     * task cu thi 2 task cung ghi vao audio_buffer_ va task cu chay tren
     * stack bi StopStream giai phong -> crash. Cho co han; qua han that
     * bai thay vi chay de. */
    for (int i = 0; i < 200 &&
            (source_task_handle_ != nullptr || play_task_handle_ != nullptr);
         ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (source_task_handle_ != nullptr || play_task_handle_ != nullptr) {
        ESP_LOGE(TAG, "Task stream cu chua thoat han; tu choi bat dau stream moi");
        is_source_active_ = false;
        is_playing_       = false;
        return false;
    }

    SetPlayerState(AudioPlayerState::Loading);

    stream_url_           = source;
    decoder_type_         = type;
    is_paused_            = false;
    current_play_time_ms_ = 0;
    total_frames_decoded_ = 0;
    buffer_size_          = 0;
    content_length_       = 0;

    ClearAudioBuffer();

    /* Launch source task */
    is_source_active_ = true;
#if AUDIO_STREAM_STATIC_TASK_CREATION == 1
    /* Stack source task PHAI o internal RAM: task nay goi HttpClient/TLS
     * connect() -> lwIP tcp_isn assert !esp_ptr_external_ram(SP) -> panic
     * khi stack nam trong PSRAM (da gap khi phat radio). 8 KB internal
     * du khi AFE dang tat; neu khong du thi bo stream thay vi crash. */
    if (source_task_stack_ == nullptr) {
        source_task_stack_ = (StackType_t*)heap_caps_malloc(AUDIO_SOURCE_TASK_STACK, MALLOC_CAP_INTERNAL);
        if (source_task_stack_ == nullptr) {
            ESP_LOGE(TAG, "Thieu internal RAM cho source task stack (%u byte)",
                     (unsigned)AUDIO_SOURCE_TASK_STACK);
            is_source_active_ = false;
            return false;
        }
    }
    if (source_task_buffer_ == nullptr) {
        source_task_buffer_ = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
        assert(source_task_buffer_ != nullptr);
    }
    source_task_handle_ = xTaskCreateStaticPinnedToCore(
        SourceTaskEntry, "stream_src",
        AUDIO_SOURCE_TASK_STACK, this,
        AUDIO_SOURCE_TASK_PRIO, source_task_stack_, source_task_buffer_,
        AUDIO_SOURCE_TASK_CORE);

    if (source_task_handle_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create source task");
        is_source_active_ = false;
        return false;
    }
#else
    BaseType_t ret = xTaskCreatePinnedToCore(
        SourceTaskEntry, "stream_src",
        AUDIO_SOURCE_TASK_STACK, this,
        AUDIO_SOURCE_TASK_PRIO, &source_task_handle_,
        AUDIO_SOURCE_TASK_CORE);
    
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create source task");
        is_source_active_ = false;
        return false;
    }
#endif

    /* Launch playback task */
    is_playing_ = true;
#if AUDIO_STREAM_STATIC_TASK_CREATION == 1
    if (play_task_stack_ == nullptr) {
        play_task_stack_ = (StackType_t*)heap_caps_malloc(AUDIO_PLAY_TASK_STACK, MALLOC_CAP_SPIRAM);
        assert(play_task_stack_ != nullptr);
    }
    if (play_task_buffer_ == nullptr) {
        play_task_buffer_ = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
        assert(play_task_buffer_ != nullptr);
    }
    play_task_handle_ = xTaskCreateStaticPinnedToCore(
        PlayTaskEntry, "stream_play",
        AUDIO_PLAY_TASK_STACK, this,
        AUDIO_PLAY_TASK_PRIO, play_task_stack_, play_task_buffer_,
        AUDIO_PLAY_TASK_CORE);
    
    if (play_task_handle_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create playback task");
        is_playing_       = false;
        is_source_active_ = false;
        return false;
    }
#else
    ret = xTaskCreatePinnedToCore(
        PlayTaskEntry, "stream_play",
        AUDIO_PLAY_TASK_STACK, this,
        AUDIO_PLAY_TASK_PRIO, &play_task_handle_,
        AUDIO_PLAY_TASK_CORE);

    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create playback task");
        is_playing_       = false;
        is_source_active_ = false;
        return false;
    }
#endif

    ESP_LOGI(TAG, "Stream tasks started");
    return true;
}

bool AudioStreamPlayer::StopStream()
{
    if (!is_playing_ && !is_source_active_) {
        return true;
    }

    ESP_LOGI(TAG, "StopStream: src=%d, play=%d",
             is_source_active_.load(), is_playing_.load());

    SetPlayerState(AudioPlayerState::Stopping);

    is_source_active_ = false;
    is_playing_       = false;
    is_paused_        = false;

    /* Wake up paused playback */
    if (pause_sem_) xSemaphoreGive(pause_sem_);

    /* Signal semaphores so tasks can exit */
    if (buffer_data_sem_)  xSemaphoreGive(buffer_data_sem_);
    if (buffer_space_sem_) xSemaphoreGive(buffer_space_sem_);

    /* Wait for source task. Task co the con block trong http->Read/Open
     * (timeout HttpClient) nen co the qua 5 s moi chet. CHI giai phong
     * stack/buffer khi task da xac nhan thoat (handle==nullptr): giai phong
     * som = task song chay tren stack da free -> crash. Neu con song thi
     * giu nguyen cap phat; StartStream se cho handle clear truoc khi tai
     * dung lai (alloc ben duoi chi khi == nullptr). */
    if (source_task_handle_) {
        for (int i = 0; i < 50 && source_task_handle_; ++i) {
            xSemaphoreGive(buffer_space_sem_);
            vTaskDelay(pdMS_TO_TICKS(100));
            if (source_task_handle_ == nullptr) break;
            if (eTaskGetState(source_task_handle_) == eDeleted) break;
        }
        if (source_task_handle_ == nullptr) {
#if AUDIO_STREAM_STATIC_TASK_CREATION == 1
            if (source_task_buffer_) {
                heap_caps_free(source_task_buffer_);
                source_task_buffer_ = nullptr;
            }
            if (source_task_stack_) {
                heap_caps_free(source_task_stack_);
                source_task_stack_ = nullptr;
            }
#endif
        } else {
            ESP_LOGW(TAG, "Source task van song sau 5s; giu stack, cho start sau");
        }
    }

    /* Wait for play task */
    if (play_task_handle_) {
        for (int i = 0; i < 50 && play_task_handle_; ++i) {
            xSemaphoreGive(buffer_data_sem_);
            if (pause_sem_) xSemaphoreGive(pause_sem_);
            vTaskDelay(pdMS_TO_TICKS(100));
            if (play_task_handle_ == nullptr) break;
            if (eTaskGetState(play_task_handle_) == eDeleted) break;
        }
        if (play_task_handle_ == nullptr) {
#if AUDIO_STREAM_STATIC_TASK_CREATION == 1
            if (play_task_buffer_) {
                heap_caps_free(play_task_buffer_);
                play_task_buffer_ = nullptr;
            }
            if (play_task_stack_) {
                heap_caps_free(play_task_stack_);
                play_task_stack_ = nullptr;
            }
#endif
        } else {
            ESP_LOGW(TAG, "Play task van song sau 5s; giu stack, cho start sau");
        }
    }

    ClearAudioBuffer();
    CleanupDecoder();
    ResetSampleRate();
    bool continue_playing = OnPlaybackFinishedAndContinue();

    /* Notify end callback */
    if (end_callback_) {
        continue_playing = end_callback_(stream_url_);
    }

    if (!continue_playing) 
    {
        SetPlayerState(AudioPlayerState::Idle);
    }

    ESP_LOGI(TAG, "Stream stopped");
    return true;
}

/* ================================================================== */
/*  Pause / Resume                                                    */
/* ================================================================== */

void AudioStreamPlayer::PauseStream()
{
    if (!is_playing_ || is_paused_) return;
    ESP_LOGI(TAG, "Pausing stream");
    is_paused_ = true;
    SetPlayerState(AudioPlayerState::Paused);
    OnPauseStateChanged(true);
}

void AudioStreamPlayer::ResumeStream()
{
    if (!is_playing_ || !is_paused_) return;
    ESP_LOGI(TAG, "Resuming stream");
    is_paused_ = false;
    if (pause_sem_) xSemaphoreGive(pause_sem_);
    SetPlayerState(AudioPlayerState::Playing);
    OnPauseStateChanged(false);
}

void AudioStreamPlayer::SetDisplayMode(DisplayMode mode)
{
    display_mode_ = mode;
}

/* ================================================================== */
/*  FreeRTOS task entry points                                        */
/* ================================================================== */

void AudioStreamPlayer::SourceTaskEntry(void* param)
{
    auto* self = static_cast<AudioStreamPlayer*>(param);
    self->SourceDataLoop(self->stream_url_);
    self->is_source_active_ = false;
    self->source_task_handle_ = nullptr;
    /* Wake playback in case it is waiting for data */
    if (self->buffer_data_sem_) xSemaphoreGive(self->buffer_data_sem_);
    vTaskDelete(nullptr);
}

void AudioStreamPlayer::PlayTaskEntry(void* param)
{
    auto* self = static_cast<AudioStreamPlayer*>(param);
    self->PlayLoop();
    self->play_task_handle_ = nullptr;
    vTaskDelete(nullptr);
}

/* ================================================================== */
/*  Default SourceDataLoop -- HTTP streaming with reconnect           */
/* ================================================================== */

void AudioStreamPlayer::SourceDataLoop(const std::string& source)
{
    ESP_LOGI(TAG, "HTTP source started: %s", source.c_str());

    if (source.empty() || source.find("http") != 0) {
        ESP_LOGE(TAG, "Invalid URL: %s", source.c_str());
        return;
    }

    /* HLS (m3u8): playlist -> segment .ts -> demux ADTS. Cac dai VOV
     * (VOV3/VOV5...) chi con HLS; source nay doc plain HTTP nen khong
     * ton TLS/mbedTLS (~40 KB internal RAM) nhu duong https cu. */
    if (source.find(".m3u8") != std::string::npos) {
        HlsSourceLoop(source);
        return;
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    /* Timeout 10 s thay vi mac dinh 30 s: Read block ngan hon -> source
     * task thoat nhanh hon khi StopStream, va radio phat hien dut som hon
     * de reconnect (buffer audio_buffer_ 256 KB du hap thu vai giay). */
    http->SetTimeout(10000);

    http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
    http->SetHeader("Accept", "*/*");
    http->SetHeader("Range", "bytes=0-");

    OnPrepareHttp(http.get());

    if (!http->Open("GET", source)) {
        ESP_LOGE(TAG, "Failed to connect: %s", source.c_str());
        return;
    }

    int status = http->GetStatusCode();
    if (status != 200 && status != 206) {
        ESP_LOGE(TAG, "HTTP status %d for: %s", status, source.c_str());
        http->Close();
        return;
    }

    ESP_LOGI(TAG, "HTTP connected, status=%d", status);

    /* Capture content length for duration estimation */
    content_length_ = http->GetBodyLength();
    ESP_LOGI(TAG, "Content-Length: %zu bytes", content_length_);

    char* buf = (char*)heap_caps_malloc(AUDIO_HTTP_CHUNK_SIZE, MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGE(TAG, "Read buffer alloc failed");
        http->Close();
        return;
    }

    size_t total = 0;
    size_t log_counter = 0;
    int reconnects = 0;

    while (is_source_active_ && is_playing_) {
        int n = http->Read(buf, AUDIO_HTTP_CHUNK_SIZE);

        if (n <= 0) {
            /* FIX 12/2026: dai truc tuyen bi server dong ket noi la chuyen
             * BINH THUONG (Icecast cat client doc cham / het segment). Truoc
             * day EOF (n==0) lam break -> player ket thuc -> im VINH VIEN
             * (log: "HTTP stream ended after 620200 bytes" roi
             * "Radio playback finished"). Dai truc tuyen: noi lai mai,
             * gian cach tang dan. File nhac giu nguyen hanh vi cu. */
            const bool live = IsLiveStream();
            if (!live && n == 0 && reconnects == 0) {
                ESP_LOGI(TAG, "HTTP stream ended after %zu bytes", total);
                break;
            }
            reconnects++;
            int delay_ms = AUDIO_RECONNECT_DELAY_MS;
            if (live) {
                delay_ms = (reconnects <= 4) ? AUDIO_RECONNECT_DELAY_MS
                           : ((reconnects <= 20) ? 3000 : 5000);
                if (reconnects == 1 || (reconnects % 10) == 0) {
                    ESP_LOGW(TAG,
                             "Dai truc tuyen ngat (read=%d), noi lai lan %d "
                             "sau %d ms (da nhan %zu byte)",
                             n, reconnects, delay_ms, total);
                }
            } else {
                ESP_LOGW(TAG, "Read failed (%d), reconnect %d/%d",
                         n, reconnects, AUDIO_MAX_RECONNECT);
                if (reconnects > AUDIO_MAX_RECONNECT) break;
            }

            vTaskDelay(pdMS_TO_TICKS(delay_ms));
            http->Close();
            if (!http->Open("GET", source)) continue;
            OnPrepareHttp(http.get());
            ESP_LOGI(TAG, "Reconnected at attempt %d", reconnects);
            continue;
        }

        reconnects = 0;

        /* Format detection on first chunk */
        if (total == 0 && n >= 4) {
            const uint8_t* d = (const uint8_t*)buf;
            if (memcmp(d, "ID3", 3) == 0) {
                ESP_LOGI(TAG, "Detected MP3 (ID3 tag)");
            } else if ((d[0] & 0xFF) == 0xFF && (d[1] & 0xE0) == 0xE0) {
                ESP_LOGI(TAG, "Detected raw MP3 frame");
            } else {
                ESP_LOGI(TAG, "Header: %02X %02X %02X %02X",
                         d[0], d[1], d[2], d[3]);
            }
        }

        if (!PushToBuffer(buf, n)) break;

        total += n;
        log_counter += n;
        if (log_counter >= AUDIO_LOG_INTERVAL) {
            log_counter = 0;
            ESP_LOGI(TAG, "Downloaded %zu bytes, buf=%zu", total, buffer_size_);
        }
    }

    heap_caps_free(buf);
    http->Close();

    ESP_LOGI(TAG, "HTTP source finished. Total: %zu bytes", total);
}

/* ================================================================== */
/*  HLS source -- m3u8 playlist + MPEG-TS demux (ADTS AAC only)       */
/* ================================================================== */

namespace {

/* GET toan bo body vao string (playlist chi vai KB). */
bool HlsHttpGetAll(const std::string& url, std::string& out, int timeout_ms)
{
    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    http->SetTimeout(timeout_ms);
    http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
    http->SetHeader("Accept", "*/*");
    if (!http->Open("GET", url)) {
        ESP_LOGW("HLS", "connect fail: %s", url.c_str());
        return false;
    }
    if (http->GetStatusCode() != 200) {
        ESP_LOGW("HLS", "HTTP %d: %s", http->GetStatusCode(), url.c_str());
        http->Close();
        return false;
    }
    char buf[2048];
    out.clear();
    out.reserve(16384);
    bool clean_eof = false;
    for (;;) {
        int n = http->Read(buf, sizeof(buf));
        if (n == 0) { clean_eof = true; break; }
        if (n < 0) break;  /* timeout/loi -> fail, playlist se retry */
        out.append(buf, (size_t)n);
        if (out.size() > 65536) break;  /* playlist khong bao gio lon the */
    }
    http->Close();
    return clean_eof && !out.empty();
}

/* Resolve URI tuong doi trong playlist theo base URL. */
std::string HlsResolveUrl(const std::string& base, const std::string& ref)
{
    if (ref.rfind("http://", 0) == 0 || ref.rfind("https://", 0) == 0) return ref;
    if (ref.find("..") != std::string::npos) {
        ESP_LOGW("HLS", "bo qua ref co '..': %s", ref.c_str());
        return "";
    }
    size_t scheme = base.find("://");
    size_t host_end = base.find('/', scheme == std::string::npos ? 0 : scheme + 3);
    std::string root = (host_end == std::string::npos) ? base : base.substr(0, host_end);
    if (ref.empty()) return base;
    if (ref[0] == '/') return root + ref;
    size_t slash = base.find_last_of('/');
    std::string dir = (slash == std::string::npos) ? root + "/" : base.substr(0, slash + 1);
    return dir + ref;
}

struct HlsPlaylist {
    int media_sequence = 0;
    int target_duration = 2;
    bool endlist = false;
    bool is_master = false;
    std::string first_variant;
    struct Seg { int seq; std::string url; };
    std::vector<Seg> segments;
};

bool HlsParsePlaylist(const std::string& text, const std::string& base, HlsPlaylist& pl)
{
    pl = HlsPlaylist();
    bool expect_uri = false;
    int seq = -1;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        std::string line = text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        size_t b = line.find_first_not_of(" \t");
        if (b != std::string::npos) line = line.substr(b);

        if (line.rfind("#EXT-X-STREAM-INF", 0) == 0) {
            pl.is_master = true;
        } else if (line.rfind("#EXT-X-MEDIA-SEQUENCE:", 0) == 0) {
            pl.media_sequence = atoi(line.c_str() + line.find(':') + 1);
        } else if (line.rfind("#EXT-X-TARGETDURATION:", 0) == 0) {
            pl.target_duration = atoi(line.c_str() + line.find(':') + 1);
        } else if (line.rfind("#EXT-X-ENDLIST", 0) == 0) {
            pl.endlist = true;
        } else if (line.rfind("#EXTINF", 0) == 0) {
            expect_uri = true;
        } else if (!line.empty() && line[0] != '#') {
            if (pl.is_master) {
                if (pl.first_variant.empty()) pl.first_variant = HlsResolveUrl(base, line);
            } else if (expect_uri) {
                if (seq < 0) seq = pl.media_sequence;
                std::string url = HlsResolveUrl(base, line);
                if (!url.empty()) pl.segments.push_back({seq++, url});
                expect_uri = false;
            }
        }
        pos = (eol == std::string::npos) ? text.size() : eol + 1;
    }
    return pl.is_master || !pl.segments.empty();
}

/* ---- MPEG-TS demux: PAT/PMT -> audio PID -> PES -> ADTS frames ---- */
struct HlsTsDemux {
    struct Section {
        bool active = false;
        int len = 0;
        int need = 0;
        uint8_t buf[1200];
        bool feed(const uint8_t* p, int n)
        {
            bool done = false;
            while (n > 0 && !done) {
                if (!active) { active = true; len = 0; need = 0; }
                int take = std::min(n, (int)sizeof(buf) - len);
                if (take <= 0) { active = false; len = 0; break; }
                memcpy(buf + len, p, take);
                len += take; p += take; n -= take;
                if (need == 0 && len >= 3)
                    need = 3 + (((buf[1] & 0x0F) << 8) | buf[2]);
                if (need > 0 && len >= need) done = true;
            }
            return done;
        }
        void reset() { active = false; len = 0; need = 0; }
    } pat, pmt;

    int pmt_pid = -1;
    int audio_pid = -1;

    /* PES header state (audio pid) */
    bool pes_hdr_pending = false;
    uint8_t pes_pre[9];
    int pes_pre_have = 0;
    int pes_skip = 0;

    /* ADTS carry + TS byte carry */
    std::vector<uint8_t> adts;
    uint8_t ts_carry[188];
    size_t ts_carry_len = 0;

    std::function<void(const uint8_t*, size_t)> out;

    void resetSegment()
    {
        pes_hdr_pending = false;
        pes_pre_have = 0;
        pes_skip = 0;
        adts.clear();
        ts_carry_len = 0;
    }

    void parsePat(const uint8_t* b, int len)
    {
        if (len < 12 || b[0] != 0x00) return;
        int pid = ((b[10] & 0x1F) << 8) | b[11];
        if (pid != pmt_pid) {
            pmt_pid = pid;
            ESP_LOGI("HLS", "PAT -> PMT pid 0x%x", pid);
        }
    }

    void parsePmt(const uint8_t* b, int len)
    {
        if (len < 16 || b[0] != 0x02) return;
        int sec_len = ((b[1] & 0x0F) << 8) | b[2];
        int sec_end = 3 + sec_len - 4; /* tru CRC32 */
        int pil = ((b[10] & 0x0F) << 8) | b[11];
        int i = 12 + pil;
        while (i + 5 <= sec_end && i + 5 <= len) {
            int st = b[i];
            int epid = ((b[i + 1] & 0x1F) << 8) | b[i + 2];
            int eslen = ((b[i + 3] & 0x0F) << 8) | b[i + 4];
            ESP_LOGI("HLS", "PMT stream_type 0x%02x pid 0x%x", st, epid);
            if (st == 0x0F && audio_pid < 0) audio_pid = epid; /* ADTS AAC */
            i += 5 + eslen;
        }
        if (audio_pid >= 0)
            ESP_LOGI("HLS", "audio PID = 0x%x", audio_pid);
    }

    void extractAdts()
    {
        while (adts.size() >= 7) {
            size_t s = 0;
            while (s + 1 < adts.size() &&
                   !(adts[s] == 0xFF && (adts[s + 1] & 0xF0) == 0xF0 &&
                     (adts[s + 1] & 0x06) == 0)) {
                s++;
            }
            if (s + 1 >= adts.size()) {
                /* giu lai byte 0xFF cuoi (co the la dau frame tiep) */
                size_t keep = (!adts.empty() && adts.back() == 0xFF) ? 1 : 0;
                size_t drop = (s < adts.size() - keep) ? s : (adts.size() - keep);
                if (drop > 0) adts.erase(adts.begin(), adts.begin() + drop);
                return;
            }
            if (s > 0) adts.erase(adts.begin(), adts.begin() + s);
            const uint8_t* h = adts.data();
            int sf_idx = (h[2] >> 2) & 0x0F;
            int frame_len = ((h[3] & 0x03) << 11) | (h[4] << 3) | ((h[5] & 0xE0) >> 5);
            if (sf_idx == 0x0F || frame_len < 7 || frame_len > 8192) {
                adts.erase(adts.begin()); /* false sync */
                continue;
            }
            if (adts.size() < (size_t)frame_len) return; /* cho them data */
            if (out) out(adts.data(), (size_t)frame_len);
            adts.erase(adts.begin(), adts.begin() + frame_len);
        }
        if (adts.size() > 16384) adts.clear(); /* mat sync -> reset */
    }

    void feedPes(const uint8_t* p, int n, bool pusi)
    {
        if (pusi) {
            /* PES moi: bo header (9 byte co dinh + header_data_length).
             * ADTS frame khong duoc nam qua ranh gioi PES -> xoa frame do. */
            pes_hdr_pending = true;
            pes_pre_have = 0;
            pes_skip = 0;
            adts.clear();
        }
        while (n > 0) {
            if (pes_hdr_pending) {
                int need = 9 - pes_pre_have;
                int take = std::min(need, n);
                memcpy(pes_pre + pes_pre_have, p, take);
                pes_pre_have += take; p += take; n -= take;
                if (pes_pre_have >= 9) {
                    if (pes_pre[0] == 0x00 && pes_pre[1] == 0x00 && pes_pre[2] == 0x01) {
                        pes_skip = pes_pre[8]; /* header_data_length */
                    } else {
                        pes_skip = 0x0FFFFFFF; /* khong phai PES header -> bo ca PES */
                    }
                    pes_hdr_pending = false;
                }
                continue;
            }
            if (pes_skip > 0) {
                int take = std::min(pes_skip, n);
                pes_skip -= take; p += take; n -= take;
                continue;
            }
            adts.insert(adts.end(), p, p + n);
            p += n; n = 0;
            extractAdts();
        }
    }

    void processPacket(const uint8_t* pkt)
    {
        if (pkt[0] != 0x47) return;
        int pid = ((pkt[1] & 0x1F) << 8) | pkt[2];
        bool pusi = (pkt[1] & 0x40) != 0;
        int afc = (pkt[3] >> 4) & 3;
        if (afc == 0 || afc == 2) return; /* khong co payload */
        const uint8_t* pay = pkt + 4;
        int paylen = 184;
        if (afc == 3) {
            int afl = pay[0];
            if (afl + 1 > paylen) return;
            pay += 1 + afl; paylen -= 1 + afl;
        }
        if (paylen <= 0) return;

        if (pid == 0 || (pmt_pid >= 0 && pid == pmt_pid)) {
            /* PSI section: PUSI -> bo pointer_field */
            if (pusi && paylen > 0) { pay++; paylen--; }
            Section& s = (pid == 0) ? pat : pmt;
            if (s.feed(pay, paylen)) {
                if (pid == 0) parsePat(s.buf, s.need);
                else parsePmt(s.buf, s.need);
                s.reset();
            }
        } else if (audio_pid >= 0 && pid == audio_pid) {
            feedPes(pay, paylen, pusi);
        }
    }

    void feed(const uint8_t* data, size_t n)
    {
        if (ts_carry_len > 0) {
            size_t need = 188 - ts_carry_len;
            size_t take = std::min(need, n);
            memcpy(ts_carry + ts_carry_len, data, take);
            ts_carry_len += take; data += take; n -= take;
            if (ts_carry_len == 188) {
                processPacket(ts_carry);
                ts_carry_len = 0;
            }
        }
        while (n >= 188) {
            processPacket(data);
            data += 188; n -= 188;
        }
        if (n > 0) {
            memcpy(ts_carry, data, n);
            ts_carry_len = n;
        }
    }
};

/* Tai 1 segment .ts, day byte qua demux. */
bool HlsFetchSegment(const std::string& url, HlsTsDemux& demux)
{
    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    http->SetTimeout(10000);
    http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
    http->SetHeader("Accept", "*/*");
    if (!http->Open("GET", url)) {
        ESP_LOGW("HLS", "segment connect fail: %s", url.c_str());
        return false;
    }
    if (http->GetStatusCode() != 200) {
        ESP_LOGW("HLS", "segment HTTP %d: %s", http->GetStatusCode(), url.c_str());
        http->Close();
        return false;
    }
    char buf[4096];
    int fails = 0;
    bool clean_eof = false;
    for (;;) {
        int n = http->Read(buf, sizeof(buf));
        if (n == 0) { clean_eof = true; break; }
        if (n < 0) {
            /* Read timeout/loi: co the segment bi cut giua chung.
             * Retry vai lan; neu van loi -> bao that bai de caller
             * refetch playlist + tai lai segment (seq chua tang). */
            if (++fails > 3) break;
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        fails = 0;
        demux.feed((const uint8_t*)buf, (size_t)n);
    }
    http->Close();
    /* Segment ~18 KB, server close sau khi gui het -> can clean EOF.
     * Thiếu byte = segment cut -> coi nhu fail, se tai lai. */
    if (!clean_eof) {
        ESP_LOGW("HLS", "segment %s doc chua tron (eof=%d)", url.c_str(), (int)clean_eof);
        return false;
    }
    return true;
}

} // namespace

void AudioStreamPlayer::HlsSourceLoop(const std::string& source)
{
    ESP_LOGI(TAG, "HLS source bat dau: %s", source.c_str());
    content_length_ = 0;

    std::string playlist_url = source;
    std::string text;
    if (!HlsHttpGetAll(playlist_url, text, 10000)) {
        ESP_LOGE(TAG, "HLS: khong tai duoc playlist %s", playlist_url.c_str());
        return;
    }

    HlsPlaylist pl;
    if (!HlsParsePlaylist(text, playlist_url, pl)) {
        ESP_LOGE(TAG, "HLS: playlist khong hop le");
        return;
    }

    /* Master playlist -> chon variant dau tien */
    if (pl.is_master) {
        if (pl.first_variant.empty()) {
            ESP_LOGE(TAG, "HLS: master khong co variant");
            return;
        }
        playlist_url = pl.first_variant;
        ESP_LOGI(TAG, "HLS master -> variant: %s", playlist_url.c_str());
        if (!HlsHttpGetAll(playlist_url, text, 10000) ||
            !HlsParsePlaylist(text, playlist_url, pl) || pl.is_master) {
            ESP_LOGE(TAG, "HLS: variant playlist loi");
            return;
        }
    }

    ESP_LOGI(TAG, "HLS media playlist: %zu segment, seq=%d, td=%ds, endlist=%d",
             pl.segments.size(), pl.media_sequence, pl.target_duration, (int)pl.endlist);

    /* Demux ~2.7 KB (2 section buffer 1200 B + carry) -> dat tren heap,
     * khong nam tren stack task (stack chi 12 KB). */
    auto demux = std::make_unique<HlsTsDemux>();
    demux->out = [this](const uint8_t* d, size_t n) { PushToBuffer(d, n); };

    int last_seq = -1;
    int playlist_fails = 0;

    while (is_source_active_ && is_playing_) {
        /* Phat cac segment moi (seq tang dan) */
        for (const auto& seg : pl.segments) {
            if (!is_source_active_ || !is_playing_) break;
            if (seg.seq <= last_seq) continue;
            demux->resetSegment();
            if (!HlsFetchSegment(seg.url, *demux)) {
                ESP_LOGW(TAG, "HLS: segment seq=%d loi, refetch playlist", seg.seq);
                break;
            }
            last_seq = seg.seq;
        }
        if (pl.endlist) break; /* VOD: phat xong */

        /* Live: cho playlist cap nhat roi tai lai. td*400 cu lam mat them
         * ~300 ms/chu ky so voi nhip segment that -> nguon khong kip bu
         * FIFO truoc khi het segment -> UDP gap. td*250 van thoai mai. */
        int delay = std::max(400, pl.target_duration * 250);
        vTaskDelay(pdMS_TO_TICKS(delay));

        if (!HlsHttpGetAll(playlist_url, text, 10000) ||
            !HlsParsePlaylist(text, playlist_url, pl)) {
            playlist_fails++;
            int backoff = std::min(10000, 1500 * playlist_fails);
            ESP_LOGW(TAG, "HLS: refetch playlist fail %d, retry %dms",
                     playlist_fails, backoff);
            vTaskDelay(pdMS_TO_TICKS(backoff));
            continue;
        }
        playlist_fails = 0;
    }

    ESP_LOGI(TAG, "HLS source ket thuc, last_seq=%d", last_seq);
}

/* ================================================================== */
/*  PushToBuffer -- thread-safe helper for subclasses                 */
/* ================================================================== */

bool AudioStreamPlayer::PushToBuffer(const void* data, size_t size)
{
    if (!data || size == 0) return false;

    uint8_t* chunk = (uint8_t*)heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (!chunk) {
        ESP_LOGE(TAG, "PSRAM alloc failed for %zu bytes", size);
        return false;
    }
    memcpy(chunk, data, size);

    /* Back-pressure: wait for space */
    while (is_source_active_ && is_playing_ && buffer_size_ >= AUDIO_BUF_MAX_SIZE) {
        xSemaphoreTake(buffer_space_sem_, pdMS_TO_TICKS(100));
    }

    if (!is_source_active_ || !is_playing_) {
        heap_caps_free(chunk);
        return false;
    }

    if (xSemaphoreTake(buffer_mutex_, pdMS_TO_TICKS(500)) == pdTRUE) {
        audio_buffer_.push(StreamAudioChunk(chunk, size));
        buffer_size_ += size;
        xSemaphoreGive(buffer_mutex_);
        xSemaphoreGive(buffer_data_sem_);
        return true;
    }

    heap_caps_free(chunk);
    ESP_LOGW(TAG, "Buffer mutex timeout in PushToBuffer");
    return false;
}

/* ================================================================== */
/*  PlayLoop -- dispatch to compressed or WAV path                    */
/* ================================================================== */

void AudioStreamPlayer::PlayLoop()
{
    ESP_LOGI(TAG, "PlayLoop started, type=%d", (int)decoder_type_);

    current_play_time_ms_ = 0;
    total_frames_decoded_ = 0;

    // NOTE: Device idle transition is now handled externally by
    // Application::EnsureIdleForMedia() before starting playback.
    SetPlayerState(AudioPlayerState::Playing);

    if (!audio_codec_) {
        ESP_LOGE(TAG, "Audio codec not available");
        is_playing_ = false;
        return;
    }
    if (!audio_codec_->output_enabled()) {
        ESP_LOGW(TAG, "%s Enabling audio output for playback", __func__);
        audio_codec_->EnableOutput(true);
    }

    /* Choose path based on decoder type */
    if (decoder_type_ == AudioDecoderType::WAV) {
        PlayLoopWav();
    } else {
        PlayLoopCompressed();
    }

    /* Common cleanup */
    if (input_buffer_) {
        heap_caps_free(input_buffer_);
        input_buffer_ = nullptr;
    }
    input_bytes_left_ = 0;

    bool was_playing = is_playing_.load();
    is_playing_ = false;

    CleanupDecoder();

    /* Notify subclass if playback ended naturally */
    if (was_playing) {
        ClearAudioBuffer();
        ResetSampleRate();

        bool continue_playing = OnPlaybackFinishedAndContinue();
        /* Notify end callback */
        if (end_callback_) {
            continue_playing = end_callback_(stream_url_);
        }

        if (!continue_playing) 
        {
            SetPlayerState(AudioPlayerState::Idle);
        }
    }

    ESP_LOGI(TAG, "PlayLoop finished");
}

/* ================================================================== */
/*  Common helpers: pause check                                       */
/* ================================================================== */

bool AudioStreamPlayer::HandlePause()
{
    /* Pause check */
    if (is_paused_) {
        xSemaphoreTake(pause_sem_, portMAX_DELAY);
        if (!is_playing_) return false;
    }
    return true;
}

/* ================================================================== */
/*  OutputPcmFrame -- mono downmix, volume amp, callbacks, audio out  */
/* ================================================================== */

void AudioStreamPlayer::OutputPcmFrame(int16_t* pcm_in, int total_samples,
                                        int channels, int sample_rate,
                                        int frame_duration_ms)
{
    /* Mono downmix */
    int16_t* mono_pcm = pcm_in;
    int      mono_count = total_samples;
    if (channels == 2) {
        int spc = total_samples / 2;
        /* Tai dung buffer (xem audio_stream_player.h): khong cap phat
         * vector moi frame tren heap internal. */
        if (mono_scratch_.size() < static_cast<size_t>(spc)) {
            mono_scratch_.resize(spc);
        }
        for (int i = 0; i < spc; ++i) {
            mono_scratch_[i] = (int16_t)((pcm_in[i * 2] + pcm_in[i * 2 + 1]) / 2);
        }
        mono_pcm   = mono_scratch_.data();
        mono_count = spc;
    }

    /* Volume amplification + chong clip.
     *
     * volume_factor_ cua dai (3.6-4.5x, xem radio_stations_) truoc day nhan
     * thang roi bao hoa o INT16: nhac da nen to dinh (KALI, MP3 320k) bi
     * clip 4-5 % so mau -> nghe RE. Nay giu nguyen do lon trung binh nhung
     * khi dinh vuot tran thi ha gain VUA DU (attack tuc thi), roi nha lai
     * tu tu ~5 %/frame (~1 s) de khong bi "tho" tung frame 20 ms. */
    /* Reserve buffer cho gain (dung lai, khong cap phat moi frame) */
    if (amp_scratch_.size() < static_cast<size_t>(mono_count)) {
        amp_scratch_.resize(mono_count);
    }
    int32_t peak = 0;
    for (int i = 0; i < mono_count; ++i) {
        const int32_t a = mono_pcm[i] < 0 ? -mono_pcm[i] : mono_pcm[i];
        if (a > peak) peak = a;
    }
    constexpr float kMaxSample = 32700.0f;
    if (peak == 0) {
        /* Frame im lang: khong doi gain (tranh ramping khi chua co tin hieu) */
        if (gain_now_ <= 0.0f) gain_now_ = volume_factor_;
    } else {
        float target = volume_factor_;
        const float need = kMaxSample / static_cast<float>(peak);
        if (need < target) target = need;
        if (gain_now_ <= 0.0f || target < gain_now_) {
            gain_now_ = target;                    /* frame dau / ha ngay */
        } else {
            gain_now_ += (target - gain_now_) * 0.05f;   /* nha cham ~1 s */
        }
    }
    if (gain_now_ < 0.01f) gain_now_ = 0.01f;

    int16_t* amp_pcm = amp_scratch_.data();
    for (int i = 0; i < mono_count; ++i) {
        int32_t s = (int32_t)(mono_pcm[i] * gain_now_);
        if (s > INT16_MAX)      s = INT16_MAX;
        else if (s < INT16_MIN) s = INT16_MIN;
        amp_pcm[i] = (int16_t)s;
    }

    /* Chan doan muc tin hieu (chi doc, khong doi xu ly): 5 s/lan in gain
     * thuc + peak/rms. Doc: gain ~ vol = khong phai ha; gain << vol = dang
     * chong clip (nguon qua to); rms ~0 = im tieng (nguon/decoder). */
    static int64_t s_diag_us;
    static uint32_t s_diag_samples, s_diag_clip;
    static float s_diag_peak, s_diag_sq;
    {
        s_diag_peak = s_diag_peak > static_cast<float>(peak) ? s_diag_peak
                                                            : static_cast<float>(peak);
        s_diag_samples += static_cast<uint32_t>(mono_count);
        for (int i = 0; i < mono_count; ++i) {
            const int32_t s = amp_pcm[i];
            s_diag_sq += static_cast<float>(s) * static_cast<float>(s);
            if (s == INT16_MAX || s == INT16_MIN) ++s_diag_clip;
        }
        const int64_t now_us = esp_timer_get_time();
        if (now_us - s_diag_us >= 5LL * 1000 * 1000) {
            s_diag_us = now_us;
            const float inv = s_diag_samples > 0
                ? 1.0f / static_cast<float>(s_diag_samples) : 0.0f;
            ESP_LOGI(TAG, "Level: gain %.2f (vol %.2f) in peak %.0f | "
                          "out rms %.0f clip %lu/%lu",
                     static_cast<double>(gain_now_),
                     static_cast<double>(volume_factor_),
                     static_cast<double>(s_diag_peak),
                     static_cast<double>(std::sqrt(s_diag_sq * inv)),
                     (unsigned long)s_diag_clip,
                     (unsigned long)s_diag_samples);
            s_diag_samples = 0;
            s_diag_clip    = 0;
            s_diag_peak    = 0.0f;
            s_diag_sq      = 0.0f;
        }
    }

    /* Notify FFT callback (handled externally by Application) */
    size_t pcm_bytes = static_cast<size_t>(mono_count) * sizeof(int16_t);
    if (fft_callback_) {
        fft_callback_(amp_pcm, pcm_bytes);
    }

    /* Notify PCM callback for custom processing */
    if (pcm_callback_) {
        pcm_callback_(amp_pcm, mono_count, 1, sample_rate);
    }

    /* Output audio through direct codec path */
    if (audio_codec_) {
        OutputPcmDirect(amp_pcm, mono_count, 1, sample_rate);
    } else {
        ESP_LOGW(TAG, "No audio codec set, PCM frame dropped");
    }
}

/* ================================================================== */
/*  OutputPcmDirect -- direct codec output                            */
/* ================================================================== */

void AudioStreamPlayer::OutputPcmDirect(int16_t* pcm_in, int total_samples,
                                         int channels, int sample_rate)
{
    if (!audio_codec_ || !pcm_in || total_samples == 0) return;

    /* Ensure codec output is enabled */
    if (!audio_codec_->output_enabled()) {
        ESP_LOGW(TAG, "%s Enabling audio output for playback", __func__);
        audio_codec_->EnableOutput(true);
    }

    /* Set sample rate if different from current codec rate */
    if (audio_codec_->output_sample_rate() != sample_rate && sample_rate > 0) {
        ESP_LOGI(TAG, "Setting codec sample rate: %d Hz", sample_rate);
        audio_codec_->SetOutputSampleRate(sample_rate);
    }

    int codec_channels = audio_codec_->output_channels();

    if (channels == 1 && codec_channels >= 2) {
        /* Mono ? Stereo: duplicate each sample */
        if (out_scratch_.size() < static_cast<size_t>(total_samples) * 2) {
            out_scratch_.resize(static_cast<size_t>(total_samples) * 2);
        }
        for (int i = 0; i < total_samples; i++) {
            out_scratch_[i * 2]     = pcm_in[i];
            out_scratch_[i * 2 + 1] = pcm_in[i];
        }
        audio_codec_->OutputData(out_scratch_.data(), total_samples * 2);
        return;
    } else if (channels == 2 && codec_channels == 1) {
        /* Stereo ? Mono: average channels */
        int frames = total_samples / 2;
        if (out_scratch_.size() < static_cast<size_t>(frames)) {
            out_scratch_.resize(frames);
        }
        for (int i = 0; i < frames; i++) {
            out_scratch_[i] = (int16_t)(((int32_t)pcm_in[i * 2] + pcm_in[i * 2 + 1]) / 2);
        }
        audio_codec_->OutputData(out_scratch_.data(), frames);
        return;
    }

    /* Same channel count: pass through. Blocking write to I2S DMA via
     * AudioCodec. */
    audio_codec_->OutputData(pcm_in, total_samples);
}

/* ================================================================== */
/*  Player state management                                           */
/* ================================================================== */

void AudioStreamPlayer::SetPlayerState(AudioPlayerState new_state)
{
    AudioPlayerState old_state = player_state_.exchange(new_state);
    if (old_state != new_state) {
        ESP_LOGW(TAG, "AudioPlayerState: %d -> %d",
                 static_cast<int>(old_state), static_cast<int>(new_state));
        if (state_callback_) {
            state_callback_(old_state, new_state);
        }
    }
}

/* ================================================================== */
/*  PlayLoopCompressed -- MP3 / AAC / FLAC decode path                */
/* ================================================================== */

void AudioStreamPlayer::PlayLoopCompressed()
{
    ESP_LOGI(TAG, "Compressed playback path");

    /* Wait for minimum buffer fill */
    size_t min_buf = AUDIO_BUF_MIN_SIZE;
    while (is_playing_ && buffer_size_ < min_buf && is_source_active_) {
        xSemaphoreTake(buffer_data_sem_, pdMS_TO_TICKS(100));
    }

    if (!InitDecoder(decoder_type_)) {
        ESP_LOGE(TAG, "Decoder init failed");
        is_playing_ = false;
        return;
    }

    /* Allocate decoder input buffer */
    input_buffer_ = (uint8_t*)heap_caps_malloc(AUDIO_DEC_INPUT_BUF_SIZE,
                                                MALLOC_CAP_SPIRAM);
    if (!input_buffer_) {
        ESP_LOGE(TAG, "Input buffer alloc failed");
        is_playing_ = false;
        return;
    }
    input_bytes_left_ = 0;

    size_t total_played = 0;
    size_t log_counter  = 0;

    while (is_playing_) {
        if (!HandlePause()) break;

        /* Fill input buffer from audio buffer */
        if (input_bytes_left_ < (AUDIO_DEC_INPUT_BUF_SIZE / 2)) {
            StreamAudioChunk chunk;
            bool got = false;

            if (xSemaphoreTake(buffer_mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (!audio_buffer_.empty()) {
                    chunk = audio_buffer_.front();
                    audio_buffer_.pop();
                    buffer_size_ -= chunk.size;
                    got = true;
                }
                xSemaphoreGive(buffer_mutex_);
                xSemaphoreGive(buffer_space_sem_);
            }

            if (!got) {
                if (!is_source_active_ && buffer_size_ == 0) {
                    ESP_LOGI(TAG, "Source ended, total=%zu", total_played);
                    break;
                }
                xSemaphoreTake(buffer_data_sem_, pdMS_TO_TICKS(50));
                continue;
            }

            if (chunk.data && chunk.size > 0) {
                size_t space = AUDIO_DEC_INPUT_BUF_SIZE - input_bytes_left_;
                size_t copy  = std::min(chunk.size, space);
                memcpy(input_buffer_ + input_bytes_left_, chunk.data, copy);
                input_bytes_left_ += copy;
                total_played += chunk.size;
                log_counter  += chunk.size;
                heap_caps_free(chunk.data);
            }
        }

        if (input_bytes_left_ <= 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        /* Decode */
        bool eos = (!is_source_active_ && buffer_size_ == 0);

        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer   = input_buffer_;
        raw.len      = (uint32_t)input_bytes_left_;
        raw.eos      = eos;
        raw.consumed = 0;
        raw.frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE;

        esp_audio_simple_dec_out_t out = {};
        if (decoder_type_ == AudioDecoderType::AAC) {
            if (dec_out_vec_.empty()) dec_out_vec_.resize(AUDIO_PCM_OUT_BUF_SIZE);
            out.buffer = dec_out_vec_.data();
            out.len    = dec_out_vec_.size();
        } else {
            out.buffer = pcm_out_buffer_;
            out.len    = (uint32_t)pcm_out_buffer_size_;
        }
        out.decoded_size = 0;
        out.needed_size  = 0;

        esp_audio_err_t ret = esp_audio_simple_dec_process(decoder_, &raw, &out);

        if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            ESP_LOGI(TAG, "Decoder needs bigger output buffer: %zu bytes",
                     out.needed_size);
            if (decoder_type_ == AudioDecoderType::AAC) {
                dec_out_vec_.resize(out.needed_size);
            } else {
                heap_caps_free(pcm_out_buffer_);
                pcm_out_buffer_size_ = out.needed_size;
                pcm_out_buffer_ = (uint8_t*)heap_caps_malloc(
                    pcm_out_buffer_size_, MALLOC_CAP_SPIRAM);
                if (!pcm_out_buffer_) { ESP_LOGE(TAG, "PCM realloc fail"); break; }
            }
            continue;
        }

        if (raw.consumed > 0) {
            input_bytes_left_ -= raw.consumed;
            if (input_bytes_left_ > 0)
                memmove(input_buffer_, input_buffer_ + raw.consumed, input_bytes_left_);
        }

        if (ret == ESP_AUDIO_ERR_DATA_LACK) { 
            ESP_LOGI(TAG, "Decoder needs more data to continue");
            vTaskDelay(pdMS_TO_TICKS(20)); continue; 
        }

        if (ret == ESP_AUDIO_ERR_CONTINUE) {
            ESP_LOGI(TAG, "Decoder requests to continue without new input");
            continue;
        }
        
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "Decoder error: %d", ret);
            if (input_bytes_left_ > 0) {
                input_bytes_left_--;
                memmove(input_buffer_, input_buffer_ + 1, input_bytes_left_);
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        /* Successful decode */
        ret = esp_audio_simple_dec_get_info(decoder_, &dec_info_);
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "Failed to get decoder info: %d", ret);
            continue;
        }

        if (!dec_info_ready_ && dec_info_.sample_rate > 0) {
            dec_info_ready_ = true;
            ESP_LOGI(TAG, "Stream: %d Hz, %d bit, %d ch, %d kbps, %d frame size",
                     dec_info_.sample_rate, dec_info_.bits_per_sample, dec_info_.channel, dec_info_.bitrate, dec_info_.frame_size);
            OnStreamInfoReady(dec_info_.sample_rate, dec_info_.bits_per_sample, dec_info_.channel, dec_info_.bitrate, dec_info_.frame_size);
        }

        total_frames_decoded_++;
        if (dec_info_.sample_rate == 0 || dec_info_.channel == 0) continue;

        int bits  = (dec_info_.bits_per_sample > 0) ? dec_info_.bits_per_sample : 16;
        int chans = (dec_info_.channel > 0) ? dec_info_.channel : 1;
        /* esp_audio_simple_dec luon tra PCM 16-bit va out.buffer duoc cast
         * int16_t*, nen bytes/sample LUON la 2 bat ke dec_info_ bao gi.
         * Neu lay bits_per_sample (co stream AAC+/SBR bao 32) thi
         * total_samples bi chia doi -> moi frame chi phat nua dau, nua sau
         * bi bo -> tieng bi lap/ngat tung 20 ms. */
        constexpr int bps = 2;
        if (bits != 16) {
            static bool s_bits_warned = false;
            if (!s_bits_warned) {
                s_bits_warned = true;
                ESP_LOGW(TAG, "dec_info bits=%d nhung PCM la 16-bit; dung bps=2", bits);
            }
        }
        int total_samples    = out.decoded_size / bps;
        int samples_per_chan = total_samples / chans;
        int frame_ms = (samples_per_chan * 1000) / dec_info_.sample_rate;
        current_play_time_ms_ += frame_ms;

        OnPcmFrame(current_play_time_ms_, dec_info_.sample_rate, chans);

        OutputPcmFrame(reinterpret_cast<int16_t*>(out.buffer),
                       total_samples, chans, dec_info_.sample_rate, frame_ms);

        if (log_counter >= AUDIO_LOG_INTERVAL) {
            log_counter = 0;
            ESP_LOGI(TAG, "Played %zu bytes, buf=%zu", total_played, buffer_size_);
        }

        if (eos && input_bytes_left_ == 0) {
            ESP_LOGI(TAG, "EOS reached");
            break;
        }
    }

    ESP_LOGI(TAG, "Compressed loop done, total=%zu", total_played);
}

/* ================================================================== */
/*  PlayLoopWav -- raw PCM passthrough for WAV files                  */
/* ================================================================== */

void AudioStreamPlayer::PlayLoopWav()
{
    ESP_LOGI(TAG, "WAV passthrough path");

    int sr = wav_info_.sample_rate;
    int ch = wav_info_.channels;

    if (sr == 0 || ch == 0) {
        ESP_LOGE(TAG, "Invalid WAV info (sr=%d, ch=%d)", sr, ch);
        is_playing_ = false;
        return;
    }

    /* Set codec sample rate */
    if (audio_codec_ && audio_codec_->output_sample_rate() != sr) {
        ESP_LOGI(TAG, "Set sample rate -> %d Hz", sr);
        audio_codec_->SetOutputSampleRate(sr);
    }

    /* Notify subclass */
    OnStreamInfoReady(sr, wav_info_.bits_per_sample, ch, 0, 0);

    /* Wait for some data */
    while (is_playing_ && buffer_size_ < AUDIO_FILE_BUF_MIN_SIZE && is_source_active_) {
        xSemaphoreTake(buffer_data_sem_, pdMS_TO_TICKS(100));
    }

    size_t total_played = 0;

    while (is_playing_) {
        if (!HandlePause()) break;

        /* Get chunk from buffer */
        StreamAudioChunk chunk;
        bool got = false;

        if (xSemaphoreTake(buffer_mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (!audio_buffer_.empty()) {
                chunk = audio_buffer_.front();
                audio_buffer_.pop();
                buffer_size_ -= chunk.size;
                got = true;
            }
            xSemaphoreGive(buffer_mutex_);
            xSemaphoreGive(buffer_space_sem_);
        }

        if (!got) {
            if (!is_source_active_ && buffer_size_ == 0) {
                ESP_LOGI(TAG, "WAV source ended, total=%zu", total_played);
                break;
            }
            xSemaphoreTake(buffer_data_sem_, pdMS_TO_TICKS(50));
            continue;
        }

        if (!chunk.data || chunk.size == 0) continue;

        /* Interpret as raw PCM */
        int total_samples    = chunk.size / sizeof(int16_t);
        int samples_per_chan = (ch > 0) ? total_samples / ch : total_samples;
        int frame_ms         = (sr > 0) ? (samples_per_chan * 1000) / sr : 0;
        current_play_time_ms_ += frame_ms;

        OnPcmFrame(current_play_time_ms_, sr, ch);

        OutputPcmFrame(reinterpret_cast<int16_t*>(chunk.data),
                       total_samples, ch, sr, frame_ms);

        total_played += chunk.size;
        heap_caps_free(chunk.data);
    }

    ESP_LOGI(TAG, "WAV loop done, total=%zu", total_played);
}

/* ================================================================== */
/*  Buffer helpers                                                    */
/* ================================================================== */

void AudioStreamPlayer::ClearAudioBuffer()
{
    if (xSemaphoreTake(buffer_mutex_, pdMS_TO_TICKS(1000)) == pdTRUE) {
        while (!audio_buffer_.empty()) {
            auto c = audio_buffer_.front();
            audio_buffer_.pop();
            if (c.data) heap_caps_free(c.data);
        }
        buffer_size_ = 0;
        xSemaphoreGive(buffer_mutex_);
    }
}

/* ================================================================== */
/*  Decoder helpers                                                   */
/* ================================================================== */

bool AudioStreamPlayer::InitDecoder(AudioDecoderType type)
{
    if (decoder_initialized_) {
        ESP_LOGW(TAG, "Decoder already initialised");
        return true;
    }

    ESP_LOGI(TAG, "Init decoder type=%d", (int)type);

    esp_audio_dec_register_default();
    esp_audio_simple_dec_register_default();

    esp_audio_simple_dec_cfg_t cfg = {};
    esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    switch (type) {
        case AudioDecoderType::AAC:
            cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
            /* VOV (va phan lon radio VN) la AAC+/HE-AAC. Khong bat SBR thi
             * giai ma sai toc do. ADTS van do decoder tu doc header. */
            aac_cfg.aac_plus_enable = true;
            cfg.dec_cfg  = &aac_cfg;
            cfg.cfg_size = sizeof(aac_cfg);
            break;
        case AudioDecoderType::FLAC:
            cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
            break;
        case AudioDecoderType::MP3:
        default:
            cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
            break;
    }
    if (type != AudioDecoderType::AAC) {
        cfg.dec_cfg  = nullptr;
        cfg.cfg_size = 0;
    }

    esp_audio_err_t ret = esp_audio_simple_dec_open(&cfg, &decoder_);
    if (ret != ESP_AUDIO_ERR_OK || !decoder_) {
        ESP_LOGE(TAG, "Decoder open failed: %d", ret);
        esp_audio_simple_dec_unregister_default();
        esp_audio_dec_unregister_default();
        return false;
    }

    pcm_out_buffer_size_ = AUDIO_PCM_OUT_BUF_SIZE;
    pcm_out_buffer_ = (uint8_t*)heap_caps_malloc(pcm_out_buffer_size_, MALLOC_CAP_SPIRAM);
    if (!pcm_out_buffer_) {
        ESP_LOGE(TAG, "PCM buffer alloc failed");
        esp_audio_simple_dec_close(decoder_);
        decoder_ = nullptr;
        return false;
    }

    if (type == AudioDecoderType::AAC) {
        dec_out_vec_.resize(AUDIO_PCM_OUT_BUF_SIZE);
    }

    memset(&dec_info_, 0, sizeof(dec_info_));
    dec_info_ready_      = false;
    decoder_initialized_ = true;
    decoder_type_        = type;

    ESP_LOGI(TAG, "Decoder ready (type=%d)", (int)type);
    return true;
}

void AudioStreamPlayer::CleanupDecoder()
{
    if (!decoder_initialized_) return;

    if (decoder_) {
        esp_audio_simple_dec_close(decoder_);
        decoder_ = nullptr;
    }
    if (pcm_out_buffer_) {
        heap_caps_free(pcm_out_buffer_);
        pcm_out_buffer_ = nullptr;
        pcm_out_buffer_size_ = 0;
    }

    /* clear() khong nha capacity: vector AAC co the phinh theo
     * needed_size. Doi bang vector rong de giai phong that (decoder da
     * close, lan phat sau resize lai). */
    std::vector<uint8_t>().swap(dec_out_vec_);
    dec_info_ready_      = false;
    decoder_initialized_ = false;

    esp_audio_simple_dec_unregister_default();
    esp_audio_dec_unregister_default();
}

AudioDecoderType AudioStreamPlayer::DetectStreamType(const uint8_t* data, size_t len)
{
    if (!data || len < 4) return AudioDecoderType::MP3;
    if (memcmp(data, "ID3", 3) == 0) return AudioDecoderType::MP3;
    if ((data[0] & 0xFF) == 0xFF && (data[1] & 0xE0) == 0xE0)
        return AudioDecoderType::MP3;
    if ((data[0] & 0xFF) == 0xFF && (data[1] & 0xF0) == 0xF0)
        return AudioDecoderType::AAC;
    return AudioDecoderType::MP3;
}

/* ================================================================== */
/*  Sample rate reset                                                 */
/* ================================================================== */

void AudioStreamPlayer::ResetSampleRate()
{
    if (audio_codec_ && audio_codec_->original_output_sample_rate() > 0 &&
        audio_codec_->output_sample_rate() != audio_codec_->original_output_sample_rate()) {
        ESP_LOGI(TAG, "Reset sample rate: %d -> %d",
                 audio_codec_->output_sample_rate(),
                 audio_codec_->original_output_sample_rate());
        /* SetOutputSampleRate tu choi gia tri <= 0, nen reset ve gia tri goc */
        audio_codec_->SetOutputSampleRate(audio_codec_->original_output_sample_rate());
    }
}
