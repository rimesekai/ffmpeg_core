#include "output.h"

#include "speed.h"
#include "ch_layout.h"
#if HAVE_WASAPI
#include "position_data.h"
#include "wasapi.h"
#define ADD_POSITION_DATA(len, have_data) if (handle->is_use_wasapi && wasapi_get_object) add_data_to_position_data(handle, (int)(len), have_data);
#define UPDATE_WASAPI_DRAIN(frames, is_eof_silence) if (handle->is_use_wasapi && wasapi_get_object) wasapi_update_drain_state(handle, (uint32_t)(frames), is_eof_silence);
#else
#define ADD_POSITION_DATA(len, have_data)
#define UPDATE_WASAPI_DRAIN(frames, is_eof_silence)
#endif
#include "mixing.h"

#include "time_util.h"

static void fill_silence(uint8_t* dst, size_t bytes, enum AVSampleFormat fmt) {
    if (!dst || bytes == 0) return;
    memset(dst, fmt == AV_SAMPLE_FMT_U8 ? 0x80 : 0, bytes);
}

static void apply_software_volume(uint8_t* stream, size_t total_samples, enum AVSampleFormat fmt, int volume) {
    if (!stream || total_samples == 0 || volume == 100) return;
    if (volume <= 0) {
        int bps = av_get_bytes_per_sample(fmt);
        if (bps > 0) {
            fill_silence(stream, total_samples * (size_t)bps, fmt);
        }
        return;
    }
    // 与 src/volume.c 中 FFmpeg volume 滤镜（volume=volume/100.0）保持一致的线性增益公式
    double gain = (double)volume / 100.0;
    switch (fmt) {
        case AV_SAMPLE_FMT_U8: {
            uint8_t* p = stream;
            for (size_t i = 0; i < total_samples; i++) {
                double v = ((double)p[i] - 128.0) * gain + 128.0;
                if (v <= 0.0) p[i] = 0;
                else if (v >= 255.0) p[i] = 255;
                else p[i] = (uint8_t)(v + 0.5);
            }
            break;
        }
        case AV_SAMPLE_FMT_S16: {
            int16_t* p = (int16_t*)stream;
            for (size_t i = 0; i < total_samples; i++) {
                double v = (double)p[i] * gain;
                if (v >= 32766.5) p[i] = INT16_MAX;
                else if (v <= -32767.5) p[i] = INT16_MIN;
                else p[i] = (int16_t)(v >= 0.0 ? (v + 0.5) : (v - 0.5));
            }
            break;
        }
        case AV_SAMPLE_FMT_S32: {
            int32_t* p = (int32_t*)stream;
            for (size_t i = 0; i < total_samples; i++) {
                double v = (double)p[i] * gain;
                if (v >= 2147483646.5) p[i] = INT32_MAX;
                else if (v <= -2147483647.5) p[i] = INT32_MIN;
                else p[i] = (int32_t)(v >= 0.0 ? (v + 0.5) : (v - 0.5));
            }
            break;
        }
        case AV_SAMPLE_FMT_S64: {
            int64_t* p = (int64_t*)stream;
            if (volume < 100) {
                for (size_t i = 0; i < total_samples; i++) {
                    int64_t s = p[i];
                    int64_t q = s / 100;
                    int64_t r = s % 100;
                    int64_t r_scaled = r * (int64_t)volume;
                    int64_t r_div = (r_scaled >= 0 ? (r_scaled + 50) : (r_scaled - 50)) / 100;
                    p[i] = q * (int64_t)volume + r_div;
                }
            } else {
                const double max_s64 = 9223372036854774784.0;
                const double min_s64 = -9223372036854775808.0;
                for (size_t i = 0; i < total_samples; i++) {
                    double v = (double)p[i] * gain;
                    if (v >= max_s64) p[i] = INT64_MAX;
                    else if (v <= min_s64) p[i] = INT64_MIN;
                    else p[i] = (int64_t)v;
                }
            }
            break;
        }
        case AV_SAMPLE_FMT_FLT: {
            float* p = (float*)stream;
            float gain_f = (float)gain;
            if (volume <= 100) {
                for (size_t i = 0; i < total_samples; i++) {
                    p[i] *= gain_f;
                }
            } else {
                for (size_t i = 0; i < total_samples; i++) {
                    float v = p[i] * gain_f;
                    if (v > 1.0f) v = 1.0f;
                    else if (v < -1.0f) v = -1.0f;
                    p[i] = v;
                }
            }
            break;
        }
        case AV_SAMPLE_FMT_DBL: {
            double* p = (double*)stream;
            if (volume <= 100) {
                for (size_t i = 0; i < total_samples; i++) {
                    p[i] *= gain;
                }
            } else {
                for (size_t i = 0; i < total_samples; i++) {
                    double v = p[i] * gain;
                    if (v > 1.0) v = 1.0;
                    else if (v < -1.0) v = -1.0;
                    p[i] = v;
                }
            }
            break;
        }
        default:
            break;
    }
}

int init_output(MusicHandle* handle, const char* device) {
    if (!handle) return FFMPEG_CORE_ERR_NULLPTR;
    if (!handle->sdl_initialized) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            return FFMPEG_CORE_ERR_SDL;
        }
        handle->sdl_initialized = 1;
    }
    SDL_AudioSpec sdl_spec;
    sdl_spec.freq = handle->decoder->sample_rate;
    sdl_spec.format = convert_to_sdl_format(handle->decoder->sample_fmt);
    if (!sdl_spec.format) {
        const char* tmp = av_get_sample_fmt_name(handle->decoder->sample_fmt);
        av_log(NULL, AV_LOG_FATAL, "Unknown sample format: %s (%i)\n", tmp ? tmp : "", handle->decoder->sample_fmt);
        return FFMPEG_CORE_ERR_UNKNOWN_SAMPLE_FMT;
    }
    sdl_spec.channels = GET_AV_CODEC_CHANNELS(handle->decoder);
    sdl_spec.samples = handle->decoder->sample_rate / 100;
    sdl_spec.callback = SDL_callback;
    sdl_spec.userdata = handle;
    memcpy(&handle->sdl_spec, &sdl_spec, sizeof(SDL_AudioSpec));
    handle->device_id = SDL_OpenAudioDevice(device, 0, &sdl_spec, &handle->sdl_spec, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (!handle->device_id) {
        av_log(NULL, AV_LOG_FATAL, "Failed to open audio device \"%s\": %s\n", device ? device : "default", SDL_GetError());
        return FFMPEG_CORE_ERR_SDL;
    }
    enum AVSampleFormat target_format = convert_to_sdl_supported_format(handle->decoder->sample_fmt);
    int re = 0;
#if NEW_CHANNEL_LAYOUT
    if (re = get_sdl_channel_layout(handle->decoder->ch_layout.nb_channels, &handle->output_channel_layout)) {
        return re;
    }
    if (re = swr_alloc_set_opts2(&handle->swrac, &handle->output_channel_layout, target_format, handle->sdl_spec.freq, &handle->decoder->ch_layout, handle->decoder->sample_fmt, handle->decoder->sample_rate, 0, NULL)) {
        return re;
    }
#else
    handle->output_channel_layout = get_sdl_channel_layout(handle->decoder->channels);
    handle->swrac = swr_alloc_set_opts(NULL, handle->output_channel_layout, target_format, handle->sdl_spec.freq, handle->decoder->channel_layout, handle->decoder->sample_fmt, handle->decoder->sample_rate, 0, NULL);
#endif
    if (!handle->swrac) {
        av_log(NULL, AV_LOG_FATAL, "Failed to allocate resample context.\n");
        return FFMPEG_CORE_ERR_OOM;
    }
    set_mixing_opts(handle);
    if ((re = swr_init(handle->swrac)) < 0) {
        return re;
    }
    if (!(handle->buffer = av_audio_fifo_alloc(target_format, GET_AV_CODEC_CHANNELS(handle->decoder), 1))) {
        av_log(NULL, AV_LOG_FATAL, "Failed to allocate buffer.\n");
        return FFMPEG_CORE_ERR_OOM;
    }
    handle->target_format = target_format;
    handle->target_format_pbytes = av_get_bytes_per_sample(target_format);
    return FFMPEG_CORE_ERR_OK;
}

enum AVSampleFormat convert_to_sdl_supported_format(enum AVSampleFormat fmt) {
    switch (fmt) {
        case AV_SAMPLE_FMT_DBL:
        case AV_SAMPLE_FMT_FLTP:
        case AV_SAMPLE_FMT_DBLP:
            return AV_SAMPLE_FMT_FLT;
        case AV_SAMPLE_FMT_U8P:
            return AV_SAMPLE_FMT_U8;
        case AV_SAMPLE_FMT_S16P:
            return AV_SAMPLE_FMT_S16;
        case AV_SAMPLE_FMT_S32P:
        case AV_SAMPLE_FMT_S64:
        case AV_SAMPLE_FMT_S64P:
            return AV_SAMPLE_FMT_S32;
        default:
            return fmt;
    }
}

SDL_AudioFormat convert_to_sdl_format(enum AVSampleFormat fmt) {
    fmt = convert_to_sdl_supported_format(fmt);
    switch (fmt) {
        case AV_SAMPLE_FMT_U8:
            return AUDIO_U8;
        case AV_SAMPLE_FMT_S16:
            return AUDIO_S16SYS;
        case AV_SAMPLE_FMT_S32:
            return AUDIO_S32SYS;
        case AV_SAMPLE_FMT_FLT:
            return AUDIO_F32SYS;
        default:
            return 0;
    }
}

void SDL_callback(void* userdata, uint8_t* stream, int len) {
    if (!userdata || !stream || len <= 0) return;
    MusicHandle* handle = (MusicHandle*)userdata;
    if (handle->target_format_pbytes <= 0 || handle->sdl_spec.channels <= 0 || handle->sdl_spec.freq <= 0) {
        fill_silence(stream, (size_t)len, handle->target_format);
        return;
    }
    size_t frame_bytes = (size_t)handle->target_format_pbytes * (size_t)handle->sdl_spec.channels;
    int samples_need = (int)((size_t)len / frame_bytes);
    if (samples_need <= 0) {
        fill_silence(stream, (size_t)len, handle->target_format);
        return;
    }
#if HAVE_WASAPI
    /// 是否获取到了Mutex3所有权
    char wasapi_get_object = 0;
    if (handle->is_use_wasapi && handle->mutex3) {
        DWORD tmp = WaitForSingleObject(handle->mutex3, 1);
        if (tmp == WAIT_OBJECT_0) {
            wasapi_get_object = 1;
        }
    }
#endif
    int max_wait_ms = handle->s ? handle->s->max_wait_buffer_time : 5;
    if (max_wait_ms < 0) max_wait_ms = 0;
#if _WIN32
    DWORD re = WaitForSingleObject(handle->mutex, (DWORD)max_wait_ms);
#else
    struct timespec ts;
    size_t now = time_time_ns();
    now += (size_t)max_wait_ms * 1000000;
    ts.tv_sec = now / 1000000000;
    ts.tv_nsec = now % 1000000000;
    int re = pthread_mutex_timedlock(&handle->mutex, &ts);
#endif
    if (re != WAIT_OBJECT_0) {
        // 无法获取Mutex所有权，填充空白数据
        fill_silence(stream, (size_t)len, handle->target_format);
        ADD_POSITION_DATA(len, 0)
#if HAVE_WASAPI
        if (wasapi_get_object) ReleaseMutex(handle->mutex3);
#endif
        return;
    }
    int buffer_size = handle->sdl_spec.freq / 5;
    int has_complex_filters = (handle->graph && !handle->is_easy_filters) ? 1 : 0;
    int main_buf_size = handle->buffer ? av_audio_fifo_size(handle->buffer) : 0;
    int flt_buf_size = handle->filters_buffer ? av_audio_fifo_size(handle->filters_buffer) : 0;
#if HAVE_WASAPI
    int is_eof_empty = (handle->is_eof && main_buf_size == 0 && (!has_complex_filters || flt_buf_size == 0)) ? 1 : 0;
    int produced_audio = 0;
#endif

    if (!has_complex_filters && main_buf_size == 0) {
        // 缓冲区没有数据，填充空白数据
        fill_silence(stream, (size_t)len, handle->target_format);
        ADD_POSITION_DATA(len, 0)
    } else if (!handle->graph) {
        int writed = av_audio_fifo_read(handle->buffer, (void**)&stream, samples_need);
        if (writed > 0) {
#if HAVE_WASAPI
            produced_audio = 1;
#endif
            if (handle->s) {
#if _WIN32
                int vol = (int)InterlockedCompareExchange((volatile LONG*)&handle->s->volume, 0, 0);
#elif defined(__GNUC__) || defined(__clang__)
                int vol = __atomic_load_n(&handle->s->volume, __ATOMIC_RELAXED);
#else
                int vol = handle->s->volume;
#endif
                if (vol != 100) {
                    apply_software_volume(stream, (size_t)writed * (size_t)handle->sdl_spec.channels, handle->target_format, vol);
                }
            }
            // 增大缓冲区开始时间
            AVRational base = { 1, handle->sdl_spec.freq };
            handle->pts += av_rescale_q_rnd(writed, base, AV_TIME_BASE_Q, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
        }
        if (writed <= 0) {
            // 读取发生错误或无数据，填充空白数据
            fill_silence(stream, (size_t)len, handle->target_format);
            ADD_POSITION_DATA(len, 0)
        } else if (writed < samples_need) {
            size_t alen = (size_t)writed * frame_bytes;
            if (alen > (size_t)len) alen = (size_t)len;
            size_t rem_len = (size_t)len - alen;
            // 不足的区域用空白数据填充
            fill_silence(stream + alen, rem_len, handle->target_format);
            ADD_POSITION_DATA(alen, 1)
            ADD_POSITION_DATA(rem_len, 0)
        } else {
            size_t alen = (size_t)samples_need * frame_bytes;
            if (alen < (size_t)len) {
                fill_silence(stream + alen, (size_t)len - alen, handle->target_format);
            }
            ADD_POSITION_DATA(len, 1)
        }
    } else if (handle->is_easy_filters) {
        AVFrame* in = av_frame_alloc(), * out = av_frame_alloc();
        int writed = 0;
        int samples_need_in = 0;
        if (!in || !out) {
            fill_silence(stream, (size_t)len, handle->target_format);
            ADD_POSITION_DATA(len, 0)
            goto end;
        }
        samples_need_in = samples_need * get_speed(handle->s ? handle->s->speed : 1.0f) / 1000;
        if (samples_need_in <= 0) samples_need_in = 1;
#if NEW_CHANNEL_LAYOUT
        if (av_channel_layout_copy(&in->ch_layout, &handle->output_channel_layout) < 0) {
            fill_silence(stream, (size_t)len, handle->target_format);
            ADD_POSITION_DATA(len, 0)
            goto end;
        }
#else
        in->channels = handle->sdl_spec.channels;
        in->channel_layout = handle->output_channel_layout;
#endif
        in->format = handle->target_format;
        in->sample_rate = handle->sdl_spec.freq;
        in->nb_samples = samples_need_in;
        if (av_frame_get_buffer(in, 0) < 0) {
            fill_silence(stream, (size_t)len, handle->target_format);
            ADD_POSITION_DATA(len, 0)
            goto end;
        }
        // 从缓冲区读取数据
        writed = av_audio_fifo_read(handle->buffer, (void**)in->data, samples_need_in);
        if (writed > 0) {
            // 增大缓冲区开始时间
            AVRational base = { 1, handle->sdl_spec.freq };
            handle->pts += av_rescale_q_rnd(writed, base, AV_TIME_BASE_Q, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
        }
        if (writed <= 0) {
            fill_silence(stream, (size_t)len, handle->target_format);
            ADD_POSITION_DATA(len, 0)
            goto end;
        }
        in->nb_samples = writed;
        // 喂给 filters 数据
        if (av_buffersrc_add_frame(handle->filter_inp, in) < 0) {
            fill_silence(stream, (size_t)len, handle->target_format);
            ADD_POSITION_DATA(len, 0)
            goto end;
        }
        // 从 filters 拿回数据
        if (av_buffersink_get_frame(handle->filter_out, out) < 0) {
            fill_silence(stream, (size_t)len, handle->target_format);
            ADD_POSITION_DATA(len, 0)
            goto end;
        }
#if HAVE_WASAPI
        if (out->nb_samples > 0) {
            produced_audio = 1;
        }
#endif
        if (out->nb_samples >= samples_need) {
            size_t le = (size_t)samples_need * frame_bytes;
            if (le > (size_t)len) le = (size_t)len;
            memcpy(stream, out->data[0], le);
            if (le < (size_t)len) {
                fill_silence(stream + le, (size_t)len - le, handle->target_format);
            }
            ADD_POSITION_DATA(len, 1)
        } else {
            size_t le = (size_t)out->nb_samples * frame_bytes;
            if (le > (size_t)len) le = (size_t)len;
            if (le > 0) {
                memcpy(stream, out->data[0], le);
                ADD_POSITION_DATA(le, 1)
            }
            if (le < (size_t)len) {
                fill_silence(stream + le, (size_t)len - le, handle->target_format);
                ADD_POSITION_DATA((size_t)len - le, 0)
            }
        }
end:
        if (in) av_frame_free(&in);
        if (out) av_frame_free(&out);
    } else if (handle->filters_buffer && flt_buf_size > 0 && (!handle->is_wait_filters || handle->is_eof || flt_buf_size > buffer_size)) {
        handle->is_wait_filters = 0;
        int writed = av_audio_fifo_read(handle->filters_buffer, (void**)&stream, samples_need);
        if (writed > 0) {
#if HAVE_WASAPI
            produced_audio = 1;
#endif
            // 增大缓冲区开始时间
            AVRational base = { 1, handle->sdl_spec.freq }, base2 = { get_speed(handle->s ? handle->s->speed : 1.0f), 1000 }, tar = { 1, 1 };
            int samples_in = (int)av_rescale_q_rnd(writed, base2, tar, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
            handle->filters_buffer_offset -= samples_in;
            if (handle->filters_buffer_offset < 0) handle->filters_buffer_offset = 0;
            handle->pts += av_rescale_q_rnd(samples_in, base, AV_TIME_BASE_Q, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
            if (handle->buffer) {
                int avail = av_audio_fifo_size(handle->buffer);
                int to_drain = samples_in < avail ? samples_in : avail;
                if (to_drain > 0) {
                    av_audio_fifo_drain(handle->buffer, to_drain);
                }
            }
        }
        if (writed <= 0) {
            // 读取发生错误或无数据，填充空白数据
            fill_silence(stream, (size_t)len, handle->target_format);
            ADD_POSITION_DATA(len, 0)
        } else if (writed < samples_need) {
            size_t alen = (size_t)writed * frame_bytes;
            if (alen > (size_t)len) alen = (size_t)len;
            size_t rem_len = (size_t)len - alen;
            // 不足的区域用空白数据填充
            fill_silence(stream + alen, rem_len, handle->target_format);
            ADD_POSITION_DATA(alen, 1)
            ADD_POSITION_DATA(rem_len, 0)
        } else {
            size_t alen = (size_t)samples_need * frame_bytes;
            if (alen < (size_t)len) {
                fill_silence(stream + alen, (size_t)len - alen, handle->target_format);
            }
            ADD_POSITION_DATA(len, 1)
        }
    } else {
        fill_silence(stream, (size_t)len, handle->target_format);
        ADD_POSITION_DATA(len, 0)
    }
#if HAVE_WASAPI
    if (produced_audio) {
        UPDATE_WASAPI_DRAIN(0, 0)
    } else {
        UPDATE_WASAPI_DRAIN(samples_need, is_eof_empty)
    }
#endif
    ReleaseMutex(handle->mutex);
#if HAVE_WASAPI
    if (wasapi_get_object) {
        ReleaseMutex(handle->mutex3);
    }
#endif
}

#if NEW_CHANNEL_LAYOUT
int get_sdl_channel_layout(int channels, AVChannelLayout* channel_layout) {
    if (!channel_layout) return FFMPEG_CORE_ERR_NULLPTR;
    switch (channels) {
        case 2:
            return av_channel_layout_from_string(channel_layout, "FL+FR");
        case 3:
            return av_channel_layout_from_string(channel_layout, "FL+FR+LFE");
        case 4:
            return av_channel_layout_from_string(channel_layout, "FL+FR+BL+BR");
        case 5:
            return av_channel_layout_from_string(channel_layout, "FL+FR+FC+BL+BR");
        case 6:
            return av_channel_layout_from_string(channel_layout, "FL+FR+FC+LFE+SL+SR");
        case 7:
            return av_channel_layout_from_string(channel_layout, "FL+FR+FC+LFE+BC+SL+SR");
        case 8:
            return av_channel_layout_from_string(channel_layout, "FL+FR+FC+LFE+BL+BR+SL+SR");
        default:
            av_channel_layout_default(channel_layout, channels);
            return FFMPEG_CORE_ERR_OK;
    }
}
#endif

#if OLD_CHANNEL_LAYOUT
uint64_t get_sdl_channel_layout(int channels) {
    switch (channels) {
        case 2:
            return av_get_channel_layout("FL+FR");
        case 3:
            return av_get_channel_layout("FL+FR+LFE");
        case 4:
            return av_get_channel_layout("FL+FR+BL+BR");
        case 5:
            return av_get_channel_layout("FL+FR+FC+BL+BR");
        case 6:
            return av_get_channel_layout("FL+FR+FC+LFE+SL+SR");
        case 7:
            return av_get_channel_layout("FL+FR+FC+LFE+BC+SL+SR");
        case 8:
            return av_get_channel_layout("FL+FR+FC+LFE+BL+BR+SL+SR");
        default:
            return av_get_default_channel_layout(channels);
    }
}
#endif
