#include "wasapi.h"

#if __MINGW32__
#include <initguid.h>
#endif
#include <Functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <malloc.h>
#include <string.h>
#include <wchar.h>
#include "cpp2c.h"
#include "err.h"
#include "linked_list.h"
#include "output.h"
#include "wchar_util.h"

#define GET_WIN_ERROR(errmsg, hr) std::string errmsg; \
if (!err::get_winerror(errmsg, hr)) errmsg = "(null)"; \
else { \
    while (errmsg.back() == '\n' || errmsg.back() == '\r') { \
        errmsg.erase(errmsg.end() - 1); \
    } \
}

#ifndef min
#define min(a,b) (((a) < (b)) ? (a) : (b))
#endif

template <typename T>
void comfree(T*& data) {
    if (data) data->Release();
    data = nullptr;
}

template <typename T>
void zeromem(T* data) {
    memset(data, 0, sizeof(T));
}

template <typename T>
void memcpy(T* dest, T* src) {
    memcpy(dest, src, sizeof(T));
}

const CLSID CLSID_MMDeviceEnumerator = __uuidof(MMDeviceEnumerator);
const IID IID_IMMDeviceEnumerator = __uuidof(IMMDeviceEnumerator);
const IID IID_IAudioClient = __uuidof(IAudioClient);
const IID IID_IAudioRenderClient = __uuidof(IAudioRenderClient);

/// 是否已经初始化
static bool wasapi_initialzed = false;
/// 被初始化的次数
static int wasapi_init_count = 0;
/// 默认设备
static IMMDevice* default_device = nullptr;
/// 设备列表
static struct LinkedList<WASAPIDevice*>* devices = nullptr;
/// 是否COM 初始化
static bool Com_init = false;

void free_WASAPIHandle(WASAPIHandle* handle) {
    if (!handle) return;
    handle->stoping = 1;
    if (handle->eve) {
        SetEvent(handle->eve);
    }
    if (handle->thread) {
        WaitForSingleObject(handle->thread, 2000);
        CloseHandle(handle->thread);
        handle->thread = nullptr;
    }
    if (handle->client) {
        handle->client->Stop();
    }
    comfree(handle->render);
    comfree(handle->client);
    if (handle->eve) {
        CloseHandle(handle->eve);
        handle->eve = nullptr;
    }
    free(handle);
}

int init_WASAPI() {
    if (wasapi_initialzed) {
        wasapi_init_count += 1;
        return FFMPEG_CORE_ERR_OK;
    }
    int re = FFMPEG_CORE_ERR_OK;
    HRESULT hr = S_OK;
    IMMDeviceEnumerator* enu = nullptr;
    IMMDeviceCollection* devicecol = nullptr;
    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (hr == S_OK || hr == S_FALSE) Com_init = true;
    else if (hr == RPC_E_CHANGED_MODE) {
        Com_init = false;
    } else {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to initilize COM enviornment: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_FAILED_INIT_WASAPI;
        goto end;
    }
    if (!SUCCEEDED(hr = CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, IID_IMMDeviceEnumerator, (void**)&enu))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to create device enumerator: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_FAILED_INIT_WASAPI;
        goto end;
    }
    if (!SUCCEEDED(hr = enu->GetDefaultAudioEndpoint(eRender, eMultimedia, &default_device))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get default audio device: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_FAILED_INIT_WASAPI;
        goto end;
    }
    if (!SUCCEEDED(hr = enu->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devicecol))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get audio devices: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_FAILED_INIT_WASAPI;
        goto end;
    }
    if (devicecol) {
        unsigned int count = 0;
        if (!SUCCEEDED(hr = devicecol->GetCount(&count))) {
            GET_WIN_ERROR(errmsg, hr);
            av_log(NULL, AV_LOG_FATAL, "Failed to get audio devices' count: %s (%lu).\n", errmsg.c_str(), hr);
            re = FFMPEG_CORE_ERR_FAILED_INIT_WASAPI;
            goto end;
        }
        for (unsigned int i = 0; i < count; i++) {
            IMMDevice* tmp = nullptr;
            WASAPIDevice* d = nullptr;
            if (!SUCCEEDED(hr = devicecol->Item(i, &tmp))) {
                GET_WIN_ERROR(errmsg, hr);
                av_log(NULL, AV_LOG_FATAL, "Failed to get audio device index %u: %s (%lu).\n", i, errmsg.c_str(), hr);
                re = FFMPEG_CORE_ERR_FAILED_INIT_WASAPI;
                goto end;
            }
            if ((re = create_WASAPIDevice(tmp, &d))) {
                goto end;
            }
            if (!linked_list_append(devices, &d)) {
                free_WASAPIDevice(d);
                re = FFMPEG_CORE_ERR_OOM;
                goto end;
            }
        }
    }
    wasapi_initialzed = true;
    wasapi_init_count += 1;
end:
    comfree(enu);
    comfree(devicecol);
    if (re != 0) {
        comfree(default_device);
        linked_list_clear(devices, free_WASAPIDevice);
    }
    return re;
}

void uninit_WASAPI() {
    if (!wasapi_init_count || !wasapi_initialzed) return;
    wasapi_init_count -= 1;
    if (!wasapi_init_count) {
        wasapi_initialzed = false;
        comfree(default_device);
        linked_list_clear(devices, free_WASAPIDevice);
        if (Com_init) CoUninitialize();
    }
}

int create_WASAPIDevice(IMMDevice* device, WASAPIDevice** output) {
    if (!device || !output) {
        comfree(device);
        return FFMPEG_CORE_ERR_NULLPTR;
    }
    WASAPIDevice* d = (WASAPIDevice*)malloc(sizeof(WASAPIDevice));
    IPropertyStore* props = nullptr;
    int re = FFMPEG_CORE_ERR_OK;
    HRESULT hr;
    PROPVARIANT prop;
    bool prop_inited = false;
    if (!d) {
        comfree(device);
        av_log(NULL, AV_LOG_FATAL, "Failed to allcoate WASAPIDevice.\n");
        return FFMPEG_CORE_ERR_OOM;
    }
    zeromem(d);
    d->device = device;
    if (!SUCCEEDED(hr = device->OpenPropertyStore(STGM_READ, &props))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get audio device's property: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMEPG_CORE_ERR_FAILED_GET_WASAPI_DEVICE_PROP;
        goto end;
    }
    PropVariantInit(&prop);
    prop_inited = true;
    if (!SUCCEEDED(hr = props->GetValue(PKEY_Device_FriendlyName, &prop))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get audio device's friendly name: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMEPG_CORE_ERR_FAILED_GET_WASAPI_DEVICE_PROP;
        goto end;
    }
    if (!cpp2c::string2char(prop.pwszVal, d->name)) {
        re = FFMPEG_CORE_ERR_OOM;
        goto end;
    }
    *output = d;
    goto end2;
end:
    free_WASAPIDevice(d);
end2:
    comfree(props);
    if (prop_inited) {
        PropVariantClear(&prop);
    }
    return re;
}

void free_WASAPIDevice(WASAPIDevice* device) {
    if (!device) return;
    comfree(device->device);
    if (device->name) {
        free(device->name);
    }
    free(device);
}

int copy_IMMDevice(IMMDevice* src, IMMDevice** out) {
    if (!src || !out) return FFMPEG_CORE_ERR_NULLPTR;
    LPWSTR id = nullptr;
    IMMDeviceEnumerator* enu = nullptr;
    int re = FFMPEG_CORE_ERR_OK;
    HRESULT hr;
    if (!SUCCEEDED(hr = src->GetId(&id))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get audio device's id: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMEPG_CORE_ERR_FAILED_GET_WASAPI_DEVICE_PROP;
        goto end;
    }
    if (!SUCCEEDED(hr = CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, IID_IMMDeviceEnumerator, (void**)&enu))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to create device enumerator: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_FAILED_INIT_WASAPI;
        goto end;
    }
    if (!SUCCEEDED(hr = enu->GetDevice(id, out))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get device from id: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_FAILED_INIT_WASAPI;
        goto end;
    }
end:
    if (id) CoTaskMemFree(id);
    comfree(enu);
    return re;
}

bool comp_device_name(WASAPIDevice* device, const wchar_t* name) {
    if (!device || !device->name || !name) return false;
    return !wcscmp(device->name, name);
}

int get_Device(const wchar_t* name, IMMDevice** result) {
    if (!result) return FFMPEG_CORE_ERR_NULLPTR;
    if (!wasapi_initialzed) return FFMPEG_CORE_ERR_WASAPI_NOT_INITED;
    if (!name) {
        *result = default_device;
        return FFMPEG_CORE_ERR_OK;
    }
    auto d = linked_list_get(devices, name, &comp_device_name);
    if (!d) return FFMPEG_CORE_ERR_WASAPI_DEVICE_NOT_FOUND;
    *result = d->d->device;
    return FFMPEG_CORE_ERR_OK;
}

int open_WASAPI_device(MusicHandle* handle, const wchar_t* name) {
    if (!handle) return FFMPEG_CORE_ERR_NULLPTR;
    handle->wasapi = (WASAPIHandle*)malloc(sizeof(WASAPIHandle));
    if (!handle->wasapi) return FFMPEG_CORE_ERR_OOM;
    zeromem(handle->wasapi);
    IMMDevice* ori = nullptr, * device = nullptr;
    int re = FFMPEG_CORE_ERR_OK;
    HRESULT hr;
    WAVEFORMATEXTENSIBLE fmt;
    WAVEFORMATEX* target_fmt = nullptr;
    REFERENCE_TIME period = 0;
    zeromem(&fmt);
    if ((re = get_Device(name, &ori))) {
        goto end;
    }
    if (!ori) {
        re = FFMPEG_CORE_ERR_WASAPI_DEVICE_NOT_FOUND;
        goto end;
    }
    if ((re = copy_IMMDevice(ori, &device))) {
        goto end;
    }
    if (!SUCCEEDED(hr = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&handle->wasapi->client))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to active device: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        goto end;
    }
    if ((re = get_format_info(handle->decoder, &fmt))) {
        goto end;
    }
    if (handle->s->enable_exclusive) {
        // 独占模式下优先在原生采样率和声道数下协商高位深 PCM（包含 24-in-32 容器）
        auto try_exact_format = [&](const WAVEFORMATEXTENSIBLE& cand) -> int {
            HRESULT chk = handle->wasapi->client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, (const WAVEFORMATEX*)&cand, nullptr);
            if (chk == S_OK) {
                WAVEFORMATEXTENSIBLE* tmp = (WAVEFORMATEXTENSIBLE*)CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE));
                if (!tmp) return FFMPEG_CORE_ERR_OOM;
                memcpy(tmp, &cand, sizeof(WAVEFORMATEXTENSIBLE));
                target_fmt = (WAVEFORMATEX*)tmp;
                return FFMPEG_CORE_ERR_OK;
            }
            if (chk == S_FALSE || chk == AUDCLNT_E_UNSUPPORTED_FORMAT) {
                return FFMPEG_CORE_ERR_OK;
            }
            GET_WIN_ERROR(errmsg, chk);
            av_log(NULL, AV_LOG_FATAL, "Failed to check format is supported by device: %s (%lu).\n", errmsg.c_str(), chk);
            return FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        };
        auto fill_pcm_cand = [](WAVEFORMATEXTENSIBLE& cand, WORD bits, WORD valid_bits) {
            cand.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
            cand.Format.wBitsPerSample = bits;
            cand.Samples.wValidBitsPerSample = valid_bits;
            cand.Format.nBlockAlign = cand.Format.wBitsPerSample * cand.Format.nChannels / 8;
            cand.Format.nAvgBytesPerSec = cand.Format.nBlockAlign * cand.Format.nSamplesPerSec;
        };
        if ((re = try_exact_format(fmt))) {
            goto end;
        }
        if (!target_fmt && fmt.SubFormat == KSDATAFORMAT_SUBTYPE_PCM && fmt.Format.wBitsPerSample == 32) {
            WAVEFORMATEXTENSIBLE cand = fmt;
            fill_pcm_cand(cand, 32, 24);
            if ((re = try_exact_format(cand))) goto end;
        }
        if (!target_fmt && fmt.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
            const WORD tries[3][2] = { {32, 32}, {32, 24}, {16, 16} };
            for (int k = 0; k < 3 && !target_fmt; k++) {
                WAVEFORMATEXTENSIBLE cand = fmt;
                fill_pcm_cand(cand, tries[k][0], tries[k][1]);
                if ((re = try_exact_format(cand))) goto end;
            }
        }
    }
    for (int i = 0; i < 16 && !target_fmt; i++) {
        if ((re = check_format_supported(handle->wasapi->client, handle->s->enable_exclusive, &fmt, &target_fmt, i))) {
            goto end;
        }
        if (target_fmt) {
            break;
        }
    }
    if (!target_fmt) {
        re = FFMPEG_CORE_ERR_WASAPI_NO_SUITABLE_FORMAT;
        goto end;
    }
    {
        REFERENCE_TIME min_period = 0;
        if (!SUCCEEDED(hr = handle->wasapi->client->GetDevicePeriod(&period, &min_period))) {
            GET_WIN_ERROR(errmsg, hr);
            av_log(NULL, AV_LOG_FATAL, "Failed to get device's period: %s (%lu).\n", errmsg.c_str(), hr);
            re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
            goto end;
        }
        if (period <= 0) period = 100000;
        if (handle->s->enable_exclusive) {
            auto init_exclusive_with_period = [&](REFERENCE_TIME req_period) -> HRESULT {
                HRESULT init_hr = handle->wasapi->client->Initialize(
                    AUDCLNT_SHAREMODE_EXCLUSIVE,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                    req_period,
                    req_period,
                    target_fmt,
                    nullptr
                );
                if (init_hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
                    av_log(NULL, AV_LOG_VERBOSE, "AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED\n");
                    uint32_t tmp = 0;
                    if (!SUCCEEDED(init_hr = handle->wasapi->client->GetBufferSize(&tmp))) {
                        return init_hr;
                    }
                    comfree(handle->wasapi->client);
                    REFERENCE_TIME tmp2 = (REFERENCE_TIME)((10000.0 * 1000.0 / target_fmt->nSamplesPerSec * tmp) + 0.5);
                    if (!SUCCEEDED(init_hr = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&handle->wasapi->client))) {
                        return init_hr;
                    }
                    init_hr = handle->wasapi->client->Initialize(
                        AUDCLNT_SHAREMODE_EXCLUSIVE,
                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                        tmp2,
                        tmp2,
                        target_fmt,
                        nullptr
                    );
                }
                return init_hr;
            };
            hr = init_exclusive_with_period(period);
            if (hr == AUDCLNT_E_INVALID_DEVICE_PERIOD && min_period > 0 && min_period != period) {
                comfree(handle->wasapi->client);
                if (!SUCCEEDED(hr = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&handle->wasapi->client))) {
                    GET_WIN_ERROR(errmsg, hr);
                    av_log(NULL, AV_LOG_FATAL, "Failed to active device: %s (%lu).\n", errmsg.c_str(), hr);
                    re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
                    goto end;
                }
                hr = init_exclusive_with_period(min_period);
            }
            if (!SUCCEEDED(hr)) {
                GET_WIN_ERROR(errmsg, hr);
                av_log(NULL, AV_LOG_FATAL, "Failed to initialize the audio client: %s (%lu).\n", errmsg.c_str(), hr);
                re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
                goto end;
            }
        } else {
            if (!SUCCEEDED(hr = handle->wasapi->client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, 0, target_fmt, nullptr))) {
                GET_WIN_ERROR(errmsg, hr);
                av_log(NULL, AV_LOG_FATAL, "Failed to initialize the audio client: %s (%lu).\n", errmsg.c_str(), hr);
                re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
                goto end;
            }
        }
    }
    if (!SUCCEEDED(hr = handle->wasapi->client->GetBufferSize(&handle->wasapi->frame_count))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get audio client's buffer size: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        goto end;
    }
    if (!SUCCEEDED(hr = handle->wasapi->client->GetService(IID_IAudioRenderClient, (void**)&handle->wasapi->render))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get renderer from audio client: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        goto end;
    }
    handle->sdl_spec.freq = target_fmt->nSamplesPerSec;
    handle->sdl_spec.channels = target_fmt->nChannels;
    if (target_fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        WAVEFORMATEXTENSIBLE* tmp = (WAVEFORMATEXTENSIBLE*)target_fmt;
        if (tmp->dwChannelMask && av_get_channel_layout_nb_channels(tmp->dwChannelMask) == target_fmt->nChannels) {
            handle->output_channel_layout = tmp->dwChannelMask;
        } else {
            handle->output_channel_layout = av_get_default_channel_layout(target_fmt->nChannels);
        }
        if (tmp->SubFormat == KSDATAFORMAT_SUBTYPE_PCM) {
#define RETURN_DATA(s) handle->target_format = s; break;
            switch (target_fmt->wBitsPerSample) {
                case 8:
                    RETURN_DATA(AV_SAMPLE_FMT_U8);
                case 16:
                    RETURN_DATA(AV_SAMPLE_FMT_S16);
                case 32:
                    RETURN_DATA(AV_SAMPLE_FMT_S32);
                case 64:
                    RETURN_DATA(AV_SAMPLE_FMT_S64);
                default:
                    re = FFMPEG_CORE_ERR_WASAPI_NO_SUITABLE_FORMAT;
                    goto end;
            }

        } else if (tmp->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
            switch (target_fmt->wBitsPerSample) {
                case 32:
                    RETURN_DATA(AV_SAMPLE_FMT_FLT);
                case 64:
                    RETURN_DATA(AV_SAMPLE_FMT_DBL);
                default:
                    re = FFMPEG_CORE_ERR_WASAPI_NO_SUITABLE_FORMAT;
                    goto end;
            }
#undef RETURN_DATA
        } else {
            re = FFMPEG_CORE_ERR_WASAPI_NO_SUITABLE_FORMAT;
            goto end;
        }
    } else {
        handle->output_channel_layout = av_get_default_channel_layout(target_fmt->nChannels);
        if (target_fmt->wFormatTag == WAVE_FORMAT_PCM) {
#define RETURN_DATA(s) handle->target_format = s; break;
            switch (target_fmt->wBitsPerSample) {
            case 8:
                RETURN_DATA(AV_SAMPLE_FMT_U8);
            case 16:
                RETURN_DATA(AV_SAMPLE_FMT_S16);
            case 32:
                RETURN_DATA(AV_SAMPLE_FMT_S32);
            case 64:
                RETURN_DATA(AV_SAMPLE_FMT_S64);
            default:
                re = FFMPEG_CORE_ERR_WASAPI_NO_SUITABLE_FORMAT;
                goto end;
            }

        } else if (target_fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            switch (target_fmt->wBitsPerSample) {
            case 32:
                RETURN_DATA(AV_SAMPLE_FMT_FLT);
            case 64:
                RETURN_DATA(AV_SAMPLE_FMT_DBL);
            default:
                re = FFMPEG_CORE_ERR_WASAPI_NO_SUITABLE_FORMAT;
                goto end;
            }
#undef RETURN_DATA
        } else {
            re = FFMPEG_CORE_ERR_WASAPI_NO_SUITABLE_FORMAT;
            goto end;
        }
    }
    handle->target_format_pbytes = av_get_bytes_per_sample(handle->target_format);
    handle->wasapi->eve = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!handle->wasapi->eve) {
        re = FFMPEG_CORE_ERR_FAILED_CREATE_EVENT;
        goto end;
    }
    if (!SUCCEEDED(hr = handle->wasapi->client->SetEventHandle(handle->wasapi->eve))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to set event handle to audio client: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        goto end;
    }
    {
        uint8_t* init_data = nullptr;
        if (SUCCEEDED(handle->wasapi->render->GetBuffer(handle->wasapi->frame_count, &init_data)) && init_data) {
            memset(init_data, 0, (size_t)handle->wasapi->frame_count * handle->target_format_pbytes * handle->sdl_spec.channels);
            handle->wasapi->render->ReleaseBuffer(handle->wasapi->frame_count, AUDCLNT_BUFFERFLAGS_SILENT);
        }
    }
    handle->wasapi->thread = CreateThread(nullptr, 0, wasapi_loop, handle, 0, nullptr);
    if (!handle->wasapi->thread) {
        re = FFMPEG_CORE_ERR_FAILED_CREATE_THREAD;
        goto end;
    }
end:
    comfree(device);
    if (target_fmt) {
        CoTaskMemFree(target_fmt);
    }
    if (re) {
        free_WASAPIHandle(handle->wasapi);
        handle->wasapi = nullptr;
    }
    return re;
}

void close_WASAPI_device(MusicHandle* handle) {
    if (!handle || !handle->wasapi) return;
    free_WASAPIHandle(handle->wasapi);
    handle->wasapi = nullptr;
}

int32_t get_WASAPI_channel_mask(int64_t channel_layout, int channels) {
    if (channel_layout == 0) channel_layout = av_get_default_channel_layout(channels);
    return channel_layout & (int32_t)0xffffffff;
}

int format_is_pcm(enum AVSampleFormat fmt) {
    switch (fmt) {
        case AV_SAMPLE_FMT_U8:
        case AV_SAMPLE_FMT_S16:
        case AV_SAMPLE_FMT_S32:
        case AV_SAMPLE_FMT_U8P:
        case AV_SAMPLE_FMT_S16P:
        case AV_SAMPLE_FMT_S32P:
        case AV_SAMPLE_FMT_S64:
        case AV_SAMPLE_FMT_S64P:
            return 1;
        default:
            return 0;
    }
}

int get_format_info(AVCodecContext* context, WAVEFORMATEXTENSIBLE* format) {
    if (!context || !format) return FFMPEG_CORE_ERR_NULLPTR;
    format->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    AVSampleFormat fmt = convert_to_sdl_supported_format(context->sample_fmt);
    format->Format.nChannels = context->channels;
    format->Format.nSamplesPerSec = context->sample_rate;
    format->Format.wBitsPerSample = av_get_bytes_per_sample(fmt) * 8;
    format->Format.nBlockAlign = format->Format.wBitsPerSample * context->channels / 8;
    format->Format.nAvgBytesPerSec = format->Format.nBlockAlign * context->sample_rate;
    format->Format.cbSize = 22;
    format->Samples.wValidBitsPerSample = format->Format.wBitsPerSample;
    format->dwChannelMask = get_WASAPI_channel_mask(context->channel_layout, context->channels);
    format->SubFormat = format_is_pcm(fmt) ? KSDATAFORMAT_SUBTYPE_PCM : KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return FFMPEG_CORE_ERR_OK;
}

int check_format_supported(IAudioClient* client, int exclusive, WAVEFORMATEXTENSIBLE* base, WAVEFORMATEX** result, int change) {
    if (!client || !base || !result) return FFMPEG_CORE_ERR_NULLPTR;
    HRESULT hr;
    WAVEFORMATEXTENSIBLE fmt;
    memcpy(&fmt, base);
    if (change & WASAPI_FORMAT_CHANGE_FORMAT) {
        fmt.SubFormat = fmt.SubFormat == KSDATAFORMAT_SUBTYPE_PCM ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
        if (fmt.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
            fmt.Format.wBitsPerSample = 32;
            fmt.Samples.wValidBitsPerSample = 32;
        } else {
            fmt.Format.wBitsPerSample = 16;
            fmt.Samples.wValidBitsPerSample = 16;
        }
    }
    if (change & WASAPI_FORMAT_CHANGE_BITS) {
        if (fmt.SubFormat == KSDATAFORMAT_SUBTYPE_PCM) {
            fmt.Format.wBitsPerSample = 16;
            fmt.Samples.wValidBitsPerSample = 16;
        }
    }
    if (change & WASAPI_FORMAT_CHANGE_CHANNELS) {
        fmt.Format.nChannels = 2;
        fmt.dwChannelMask = get_WASAPI_channel_mask(0, 2);
    }
    if (change & WASAPI_FORMAT_CHANGE_SAMPLE_RATES) {
        fmt.Format.nSamplesPerSec = 48000;
    }
    fmt.Format.nBlockAlign = fmt.Format.wBitsPerSample * fmt.Format.nChannels / 8;
    fmt.Format.nAvgBytesPerSec = fmt.Format.nBlockAlign * fmt.Format.nSamplesPerSec;
    hr = client->IsFormatSupported(exclusive ? AUDCLNT_SHAREMODE_EXCLUSIVE : AUDCLNT_SHAREMODE_SHARED, (const WAVEFORMATEX*)&fmt, exclusive ? nullptr : result);
    if (hr == S_OK) {
        WAVEFORMATEXTENSIBLE* tmp = (WAVEFORMATEXTENSIBLE*)CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE));
        memcpy(tmp, &fmt);
        *result = (WAVEFORMATEX*)tmp;
        return FFMPEG_CORE_ERR_OK;
    } else if (hr == S_FALSE) {
        return FFMPEG_CORE_ERR_OK;
    } else if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT) {
        return FFMPEG_CORE_ERR_OK;
    } else {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to check format is supported by device: %s (%lu).\n", errmsg.c_str(), hr);
        return FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
    }
}

int init_wasapi_output(MusicHandle* handle, const char* device) {
    if (!handle) return FFMPEG_CORE_ERR_NULLPTR;
    std::string d;
    if (device) d = device;
    int re = FFMPEG_CORE_ERR_OK;
    std::wstring tmp;
    if (!d.empty() && !wchar_util::str_to_wstr(tmp, d, CP_UTF8)) {
        re = FFMPEG_CORE_ERR_INVALID_DEVICE_NAME;
        goto end;
    }
    if ((re = init_WASAPI())) {
        goto end;
    }
    handle->wasapi_initialized = 1;
    if ((re = open_WASAPI_device(handle, tmp.empty() ? nullptr : tmp.c_str()))) {
        goto end;
    }
    handle->swrac = swr_alloc_set_opts(NULL, handle->output_channel_layout, handle->target_format, handle->sdl_spec.freq, handle->decoder->channel_layout, handle->decoder->sample_fmt, handle->decoder->sample_rate, 0, NULL);
    if (!handle->swrac) {
        av_log(NULL, AV_LOG_FATAL, "Failed to allocate resample context.\n");
        re = FFMPEG_CORE_ERR_OOM;
        goto end;
    }
    if ((re = swr_init(handle->swrac)) < 0) {
        goto end;
    }
    if (!(handle->buffer = av_audio_fifo_alloc(handle->target_format, handle->sdl_spec.channels, 1))) {
        av_log(NULL, AV_LOG_FATAL, "Failed to allocate buffer.\n");
        re = FFMPEG_CORE_ERR_OOM;
        goto end;
    }
end:
    return re;
}

#define DEAL_WASAPI_LOOP_ERROR(expr) if (!SUCCEEDED(expr)) { \
w->have_err = 1; \
w->err = hr; \
goto end; \
}

DWORD WINAPI wasapi_loop2(LPVOID handle) {
    MusicHandle* h = (MusicHandle*)handle;
    WASAPIHandle* w = h->wasapi;
    HRESULT hr;
    uint32_t padding;
    uint8_t* data = nullptr;
    uint32_t count;
    BOOL toDo = 0;
    {
        char buf[AV_TS_MAX_STRING_SIZE];
        AVRational base = { 1, h->sdl_spec.freq };
        av_ts_make_time_string(buf, w->frame_count, &base);
        av_log(NULL, AV_LOG_VERBOSE, "WASAPI buffer length: %s\n", buf);
    }
    while (1) {
        if (w->stoping) break;
        DEAL_WASAPI_LOOP_ERROR(hr = w->client->GetCurrentPadding(&padding));
        if (padding < w->frame_count / 2) {
            toDo = 1;
        }
        if (toDo) {
            count = w->frame_count - padding;
            DEAL_WASAPI_LOOP_ERROR(hr = w->render->GetBuffer(count, &data));
            SDL_callback((void*)handle, data, count * h->target_format_pbytes * h->sdl_spec.channels);
        } else {
            Sleep(1);
        }
    end:
        if (data) {
            if (!SUCCEEDED(hr = w->render->ReleaseBuffer(count, 0))) {
                w->have_err = 1;
                w->err = hr;
            }
        }
        data = nullptr;
        toDo = 0;
    }
    return FFMPEG_CORE_ERR_OK;
}

DWORD WINAPI wasapi_loop(LPVOID handle) {
    MusicHandle* h = (MusicHandle*)handle;
    WASAPIHandle* w = h->wasapi;
    DWORD task_index = 0;
    HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
    if (!avrt) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }
    {
        char buf[AV_TS_MAX_STRING_SIZE];
        AVRational base = { 1, h->sdl_spec.freq };
        av_ts_make_time_string(buf, w->frame_count, &base);
        av_log(NULL, AV_LOG_VERBOSE, "WASAPI buffer length: %s\n", buf);
    }
    DWORD ret_code = FFMPEG_CORE_ERR_OK;
    while (1) {
        if (w->stoping) break;
        DWORD re = WaitForSingleObject(w->eve, 50);
        if (w->stoping) break;
        if (re == WAIT_TIMEOUT) {
            continue;
        } else if (re == WAIT_OBJECT_0) {
            HRESULT hr = S_OK;
            uint32_t padding = 0;
            uint8_t* data = nullptr;
            uint32_t count = 0;
            DWORD flags = 0;
            if (h->s->enable_exclusive) {
                count = w->frame_count;
            } else {
                DEAL_WASAPI_LOOP_ERROR(hr = w->client->GetCurrentPadding(&padding));
                if (padding >= w->frame_count) {
                    continue;
                }
                count = w->frame_count - padding;
            }
            if (count == 0) {
                continue;
            }
            hr = w->render->GetBuffer(count, &data);
            if (hr == AUDCLNT_E_BUFFER_TOO_LARGE) {
                continue;
            }
            DEAL_WASAPI_LOOP_ERROR(hr);
            if (w->is_playing) {
                SDL_callback((void*)handle, data, (int)((size_t)count * h->target_format_pbytes * h->sdl_spec.channels));
            } else {
                flags = AUDCLNT_BUFFERFLAGS_SILENT;
            }
end:
            if (data) {
                if (!SUCCEEDED(hr = w->render->ReleaseBuffer(count, flags))) {
                    w->have_err = 1;
                    w->err = hr;
                }
            }
        } else {
            ret_code = FFMPEG_CORE_ERR_WAIT_MUTEX_FAILED;
            break;
        }
    }
    if (avrt) {
        AvRevertMmThreadCharacteristics(avrt);
    }
    return ret_code;
}

void play_WASAPI_device(MusicHandle* handle, int play) {
    if (!handle || !handle->wasapi) return;
    handle->wasapi->is_playing = play ? 1 : 0;
    if (handle->wasapi->is_playing) handle->wasapi->client->Start();
    else handle->wasapi->client->Stop();
}
