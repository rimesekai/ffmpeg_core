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
#include "position_data.h"
#include "wchar_util.h"
#include "ch_layout.h"
#include "mixing.h"

#define GET_WIN_ERROR(errmsg, hr) std::string errmsg; \
if (!err::get_winerror(errmsg, hr)) errmsg = "(null)"; \
else { \
    while (!errmsg.empty() && (errmsg.back() == '\n' || errmsg.back() == '\r')) { \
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
    InterlockedExchange(&handle->stoping, 1);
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
    if (handle->pack_buf) {
        free(handle->pack_buf);
        handle->pack_buf = nullptr;
        handle->pack_buf_size = 0;
    }
    if (handle->device_name) free(handle->device_name);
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

int open_WASAPI_device(MusicHandle* handle, const wchar_t* name, bool allow_change_device) {
    if (!handle) return FFMPEG_CORE_ERR_NULLPTR;
    WASAPIHandle* w = (WASAPIHandle*)malloc(sizeof(WASAPIHandle));
    if (!w) return FFMPEG_CORE_ERR_OOM;
    zeromem(w);
    IMMDevice* ori = nullptr, * device = nullptr;
    int re = FFMPEG_CORE_ERR_OK;
    HRESULT hr;
    WAVEFORMATEXTENSIBLE fmt;
    WAVEFORMATEX* target_fmt = nullptr;
    REFERENCE_TIME period = 0;
    REFERENCE_TIME min_period = 0;
    zeromem(&fmt);
    if ((re = get_Device(name, &ori))) {
        goto end;
    }
    if (!ori && !allow_change_device) {
        re = FFMPEG_CORE_ERR_WASAPI_DEVICE_NOT_FOUND;
        goto end;
    } else if (!ori) {
        if ((re = get_Device(nullptr, &ori))) {
            goto end;
        }
        if (!ori) {
            re = FFMPEG_CORE_ERR_WASAPI_DEVICE_NOT_FOUND;
            goto end;
        }
    }
    if (name) {
        if (!cpp2c::string2char(name, w->device_name)) {
            re = FFMPEG_CORE_ERR_OOM;
            goto end;
        }
    }
    if ((re = copy_IMMDevice(ori, &device))) {
        goto end;
    }
    if (!SUCCEEDED(hr = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&w->client))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to active device: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        goto end;
    }
    if ((re = get_format_info(handle->decoder, &fmt))) {
        goto end;
    }
    if (handle->is_exclusive) {
        // 独占模式下优先在原生采样率和声道数下协商高位深 PCM（包含 24-in-32 容器与 24-bit packed）
        auto try_exact_format = [&](const WAVEFORMATEXTENSIBLE& cand) -> int {
            HRESULT chk = w->client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, (const WAVEFORMATEX*)&cand, nullptr);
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
            if (chk == AUDCLNT_E_DEVICE_IN_USE) {
                av_log(NULL, AV_LOG_FATAL, "Failed to check exclusive format: device is in use by another application (0x%08lx: %s).\n", (unsigned long)chk, errmsg.c_str());
            } else if (chk == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED) {
                av_log(NULL, AV_LOG_FATAL, "Failed to check exclusive format: exclusive mode is disabled in Windows sound settings (0x%08lx: %s).\n", (unsigned long)chk, errmsg.c_str());
            } else {
                av_log(NULL, AV_LOG_FATAL, "Failed to check format is supported by device: %s (0x%08lx).\n", errmsg.c_str(), (unsigned long)chk);
            }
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
            const WORD tries[2][2] = { {32, 24}, {24, 24} };
            for (int k = 0; k < 2 && !target_fmt; k++) {
                WAVEFORMATEXTENSIBLE cand = fmt;
                fill_pcm_cand(cand, tries[k][0], tries[k][1]);
                if ((re = try_exact_format(cand))) goto end;
            }
        }
        if (!target_fmt && fmt.SubFormat == KSDATAFORMAT_SUBTYPE_PCM && fmt.Format.wBitsPerSample == 16) {
            const WORD tries[3][2] = { {32, 32}, {32, 24}, {24, 24} };
            for (int k = 0; k < 3 && !target_fmt; k++) {
                WAVEFORMATEXTENSIBLE cand = fmt;
                fill_pcm_cand(cand, tries[k][0], tries[k][1]);
                if ((re = try_exact_format(cand))) goto end;
            }
        }
        if (!target_fmt && fmt.SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
            const WORD tries[4][2] = { {32, 32}, {32, 24}, {24, 24}, {16, 16} };
            for (int k = 0; k < 4 && !target_fmt; k++) {
                WAVEFORMATEXTENSIBLE cand = fmt;
                fill_pcm_cand(cand, tries[k][0], tries[k][1]);
                if ((re = try_exact_format(cand))) goto end;
            }
        }
    }
    for (int i = 0; i < 16 && !target_fmt; i++) {
        if ((re = check_format_supported(w->client, handle->is_exclusive, &fmt, &target_fmt, i))) {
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
    if (!SUCCEEDED(hr = w->client->GetDevicePeriod(&period, &min_period))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get device's period: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        goto end;
    }
    if (period <= 0) period = 100000;
    if (handle->is_exclusive) {
        auto init_exclusive_with_period = [&](REFERENCE_TIME req_period) -> HRESULT {
            HRESULT init_hr = w->client->Initialize(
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
                if (!SUCCEEDED(init_hr = w->client->GetBufferSize(&tmp))) {
                    return init_hr;
                }
                comfree(w->client);
                REFERENCE_TIME tmp2 = (REFERENCE_TIME)((10000.0 * 1000.0 / target_fmt->nSamplesPerSec * tmp) + 0.5);
                if (!SUCCEEDED(init_hr = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&w->client))) {
                    return init_hr;
                }
                init_hr = w->client->Initialize(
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
        REFERENCE_TIME req_period = period;
        if (min_period > 0 && handle->s && handle->s->wasapi_min_buffer_time > 0) {
            req_period = get_WASAPI_buffer_time(min_period, handle->s->wasapi_min_buffer_time);
        }
        hr = init_exclusive_with_period(req_period);
        auto is_period_retryable = [](HRESULT code) {
            return code == AUDCLNT_E_INVALID_DEVICE_PERIOD || code == AUDCLNT_E_BUFFER_SIZE_ERROR || code == E_INVALIDARG;
        };
        if (is_period_retryable(hr) && req_period != period) {
            comfree(w->client);
            if (SUCCEEDED(hr = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&w->client))) {
                hr = init_exclusive_with_period(period);
            }
        }
        if (is_period_retryable(hr) && min_period > 0 && min_period != period) {
            comfree(w->client);
            if (SUCCEEDED(hr = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&w->client))) {
                hr = init_exclusive_with_period(min_period);
            }
        }
        if (!SUCCEEDED(hr)) {
            GET_WIN_ERROR(errmsg, hr);
            if (hr == AUDCLNT_E_DEVICE_IN_USE) {
                av_log(NULL, AV_LOG_FATAL, "Failed to initialize WASAPI exclusive mode: device is in use by another application (0x%08lx: %s).\n", (unsigned long)hr, errmsg.c_str());
            } else if (hr == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED) {
                av_log(NULL, AV_LOG_FATAL, "Failed to initialize WASAPI exclusive mode: exclusive mode is disabled in Windows sound settings (0x%08lx: %s).\n", (unsigned long)hr, errmsg.c_str());
            } else {
                av_log(NULL, AV_LOG_FATAL, "Failed to initialize the audio client: %s (0x%08lx).\n", errmsg.c_str(), (unsigned long)hr);
            }
            re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
            goto end;
        }
    } else {
        if (!SUCCEEDED(hr = w->client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, 0, target_fmt, nullptr))) {
            GET_WIN_ERROR(errmsg, hr);
            av_log(NULL, AV_LOG_FATAL, "Failed to initialize the audio client: %s (%lu).\n", errmsg.c_str(), hr);
            re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
            goto end;
        }
    }
    if (!SUCCEEDED(hr = w->client->GetBufferSize(&w->frame_count))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get audio client's buffer size: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        goto end;
    }
    {
        AVRational base = { 1, (int)target_fmt->nSamplesPerSec };
        AVRational target = { 1, AV_TIME_BASE };
        w->frame_pts = av_rescale_q_rnd(w->frame_count, base, target, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
    }
    if (!SUCCEEDED(hr = w->client->GetService(IID_IAudioRenderClient, (void**)&w->render))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to get renderer from audio client: %s (%lu).\n", errmsg.c_str(), hr);
        re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        goto end;
    }
    handle->sdl_spec.freq = target_fmt->nSamplesPerSec;
    handle->sdl_spec.channels = target_fmt->nChannels;
#if NEW_CHANNEL_LAYOUT
    av_channel_layout_uninit(&handle->output_channel_layout);
#endif
    if (target_fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        WAVEFORMATEXTENSIBLE* tmp = (WAVEFORMATEXTENSIBLE*)target_fmt;
        if (tmp->dwChannelMask && get_channel_layout_channels(tmp->dwChannelMask) == target_fmt->nChannels) {
#if NEW_CHANNEL_LAYOUT
            if ((re = av_channel_layout_from_mask(&handle->output_channel_layout, tmp->dwChannelMask))) {
                goto end;
            }
#else
            handle->output_channel_layout = tmp->dwChannelMask;
#endif
        } else {
#if NEW_CHANNEL_LAYOUT
            av_channel_layout_default(&handle->output_channel_layout, target_fmt->nChannels);
#else
            handle->output_channel_layout = av_get_default_channel_layout(target_fmt->nChannels);
#endif
        }
        if (tmp->SubFormat == KSDATAFORMAT_SUBTYPE_PCM) {
#define RETURN_DATA(s) handle->target_format = s; break;
            switch (target_fmt->wBitsPerSample) {
                case 8:
                    RETURN_DATA(AV_SAMPLE_FMT_U8);
                case 16:
                    RETURN_DATA(AV_SAMPLE_FMT_S16);
                case 24:
                    w->is_24bit_packed = 1;
                    RETURN_DATA(AV_SAMPLE_FMT_S32);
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
#if NEW_CHANNEL_LAYOUT
        av_channel_layout_default(&handle->output_channel_layout, target_fmt->nChannels);
#else
        handle->output_channel_layout = av_get_default_channel_layout(target_fmt->nChannels);
#endif
        if (target_fmt->wFormatTag == WAVE_FORMAT_PCM) {
#define RETURN_DATA(s) handle->target_format = s; break;
            switch (target_fmt->wBitsPerSample) {
            case 8:
                RETURN_DATA(AV_SAMPLE_FMT_U8);
            case 16:
                RETURN_DATA(AV_SAMPLE_FMT_S16);
            case 24:
                w->is_24bit_packed = 1;
                RETURN_DATA(AV_SAMPLE_FMT_S32);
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
    if (w->is_24bit_packed) {
        size_t buf_size = (size_t)w->frame_count * (size_t)handle->sdl_spec.channels * (size_t)handle->target_format_pbytes;
        w->pack_buf = (uint8_t*)malloc(buf_size);
        if (!w->pack_buf) {
            av_log(NULL, AV_LOG_FATAL, "Failed to allocate 24-bit packed scratch buffer (%zu bytes).\n", buf_size);
            re = FFMPEG_CORE_ERR_OOM;
            goto end;
        }
        w->pack_buf_size = buf_size;
    }
    av_log(NULL, AV_LOG_VERBOSE, "WASAPI opened (%s): %lu Hz, %u ch, %u-bit%s, buffer %u frames.\n",
        handle->is_exclusive ? "exclusive" : "shared",
        (unsigned long)target_fmt->nSamplesPerSec,
        (unsigned int)target_fmt->nChannels,
        (unsigned int)target_fmt->wBitsPerSample,
        w->is_24bit_packed ? " packed" : "",
        w->frame_count);
    w->eve = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!w->eve) {
        re = FFMPEG_CORE_ERR_FAILED_CREATE_EVENT;
        goto end;
    }
    if (!SUCCEEDED(hr = w->client->SetEventHandle(w->eve))) {
        GET_WIN_ERROR(errmsg, hr);
        av_log(NULL, AV_LOG_FATAL, "Failed to set event handle to audio client: %s (0x%08lx).\n", errmsg.c_str(), (unsigned long)hr);
        re = FFMPEG_CORE_ERR_WASAPI_FAILED_OPEN_DEVICE;
        goto end;
    }
    {
        uint8_t* init_data = nullptr;
        if (SUCCEEDED(w->render->GetBuffer(w->frame_count, &init_data)) && init_data) {
            size_t wasapi_bps = w->is_24bit_packed ? 3 : (size_t)handle->target_format_pbytes;
            int silence_byte = (handle->target_format == AV_SAMPLE_FMT_U8) ? 0x80 : 0;
            memset(init_data, silence_byte, (size_t)w->frame_count * wasapi_bps * (size_t)handle->sdl_spec.channels);
            w->render->ReleaseBuffer(w->frame_count, AUDCLNT_BUFFERFLAGS_SILENT);
        }
    }
    {
        DWORD mr = handle->mutex3 ? WaitForSingleObject(handle->mutex3, 3000) : WAIT_FAILED;
        handle->wasapi = w;
        w->thread = CreateThread(nullptr, 0, wasapi_loop, handle, 0, nullptr);
        if (!w->thread) {
            handle->wasapi = nullptr;
            re = FFMPEG_CORE_ERR_FAILED_CREATE_THREAD;
        } else {
            SetThreadPriority(w->thread, THREAD_PRIORITY_TIME_CRITICAL);
        }
        if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex3);
    }
    if (re) {
        goto end;
    }
end:
    comfree(device);
    if (target_fmt) {
        CoTaskMemFree(target_fmt);
    }
    if (re) {
        free_WASAPIHandle(w);
    }
    return re;
}

int open_WASAPI_device(MusicHandle* handle, const wchar_t* name) {
    return open_WASAPI_device(handle, name, false);
}

void close_WASAPI_device(MusicHandle* handle) {
    if (!handle || !handle->wasapi) return;
    DWORD re = WaitForSingleObject(handle->mutex3, 3000);
    if (re == WAIT_OBJECT_0) {
        free_WASAPIHandle(handle->wasapi);
        handle->wasapi = nullptr;
        ReleaseMutex(handle->mutex3);
    } else {
        free_WASAPIHandle(handle->wasapi);
        handle->wasapi = nullptr;
    }
}

#if NEW_CHANNEL_LAYOUT
int32_t get_WASAPI_channel_mask(AVChannelLayout* channel_layout, int channels) {
    if (!channel_layout || channel_layout->nb_channels == 0 || channel_layout->order != AV_CHANNEL_ORDER_NATIVE) {
        AVChannelLayout tmp;
        zeromem(&tmp);
        av_channel_layout_default(&tmp, channels);
        int32_t re = tmp.u.mask & (int32_t)0xffffffff;
        av_channel_layout_uninit(&tmp);
        return re;
    }
    return channel_layout->u.mask & (int32_t)0xffffffff;
}
#endif

#if OLD_CHANNEL_LAYOUT
int32_t get_WASAPI_channel_mask(int64_t channel_layout, int channels) {
    if (channel_layout == 0) channel_layout = av_get_default_channel_layout(channels);
    return channel_layout & (int32_t)0xffffffff;
}
#endif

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
    format->Format.nChannels = GET_AV_CODEC_CHANNELS(context);
    format->Format.nSamplesPerSec = context->sample_rate;
    format->Format.wBitsPerSample = av_get_bytes_per_sample(fmt) * 8;
    format->Format.nBlockAlign = format->Format.wBitsPerSample * GET_AV_CODEC_CHANNELS(context) / 8;
    format->Format.nAvgBytesPerSec = format->Format.nBlockAlign * context->sample_rate;
    format->Format.cbSize = 22;
    format->Samples.wValidBitsPerSample = format->Format.wBitsPerSample;
#if NEW_CHANNEL_LAYOUT
    format->dwChannelMask = get_WASAPI_channel_mask(&context->ch_layout, context->ch_layout.nb_channels);
#else
    format->dwChannelMask = get_WASAPI_channel_mask(context->channel_layout, context->channels);
#endif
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
        if (!tmp) return FFMPEG_CORE_ERR_OOM;
        memcpy(tmp, &fmt);
        *result = (WAVEFORMATEX*)tmp;
        return FFMPEG_CORE_ERR_OK;
    } else if (hr == S_FALSE) {
        return FFMPEG_CORE_ERR_OK;
    } else if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT) {
        return FFMPEG_CORE_ERR_OK;
    } else {
        GET_WIN_ERROR(errmsg, hr);
        if (hr == AUDCLNT_E_DEVICE_IN_USE) {
            av_log(NULL, AV_LOG_FATAL, "Failed to check format: device is in use by another application (0x%08lx: %s).\n", (unsigned long)hr, errmsg.c_str());
        } else if (hr == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED) {
            av_log(NULL, AV_LOG_FATAL, "Failed to check format: exclusive mode is disabled in Windows sound settings (0x%08lx: %s).\n", (unsigned long)hr, errmsg.c_str());
        } else {
            av_log(NULL, AV_LOG_FATAL, "Failed to check format is supported by device: %s (0x%08lx).\n", errmsg.c_str(), (unsigned long)hr);
        }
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
#if NEW_CHANNEL_LAYOUT
    if ((re = swr_alloc_set_opts2(&handle->swrac, &handle->output_channel_layout, handle->target_format, handle->sdl_spec.freq, &handle->decoder->ch_layout, handle->decoder->sample_fmt, handle->decoder->sample_rate, 0, NULL))) {
        goto end;
    }
#else
    handle->swrac = swr_alloc_set_opts(NULL, handle->output_channel_layout, handle->target_format, handle->sdl_spec.freq, handle->decoder->channel_layout, handle->decoder->sample_fmt, handle->decoder->sample_rate, 0, NULL);
#endif
    if (!handle->swrac) {
        av_log(NULL, AV_LOG_FATAL, "Failed to allocate resample context.\n");
        re = FFMPEG_CORE_ERR_OOM;
        goto end;
    }
    set_mixing_opts(handle);
    if ((re = swr_init(handle->swrac)) < 0) {
        goto end;
    }
    if (!(handle->buffer = av_audio_fifo_alloc(handle->target_format, handle->sdl_spec.channels, 1))) {
        av_log(NULL, AV_LOG_FATAL, "Failed to allocate buffer.\n");
        re = FFMPEG_CORE_ERR_OOM;
        goto end;
    }
    handle->mutex3 = CreateMutexW(nullptr, FALSE, nullptr);
    if (!handle->mutex3) {
        re = FFMPEG_CORE_ERR_FAILED_CREATE_MUTEX;
        goto end;
    }
end:
    return re;
}

#define DEAL_WASAPI_LOOP_ERROR(expr) if (!SUCCEEDED(expr)) { \
w->err = hr; \
if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) h->need_reinit_wasapi = 1; \
InterlockedExchange(&w->have_err, 1); \
goto end; \
}

static uint64_t get_wasapi_drain_threshold(const MusicHandle* handle, const WASAPIHandle* w) {
    // 独占事件驱动模式为双缓冲，需经历 2 个缓冲周期才能确保最后音频帧完全播完；共享模式环形缓冲为 1 个周期
    uint64_t needed = handle->is_exclusive ? ((uint64_t)w->frame_count * 2) : (uint64_t)w->frame_count;
    if (needed > (uint64_t)(INT32_MAX / 2)) {
        needed = (uint64_t)(INT32_MAX / 2);
    }
    return needed;
}

void wasapi_update_drain_state(MusicHandle* handle, uint32_t frames, int is_eof_silence) {
    if (!handle || !handle->is_use_wasapi || !handle->wasapi) return;
    WASAPIHandle* w = handle->wasapi;
    if (!is_eof_silence) {
        InterlockedExchange(&w->eof_silent_frames, 0);
        return;
    }
    uint64_t needed = get_wasapi_drain_threshold(handle, w);
    LONG cur = InterlockedCompareExchange(&w->eof_silent_frames, 0, 0);
    if (cur < (LONG)needed) {
        LONG add = (frames > (uint32_t)(INT32_MAX / 4)) ? (LONG)(INT32_MAX / 4) : (LONG)frames;
        InterlockedExchangeAdd(&w->eof_silent_frames, add);
    }
}

int is_wasapi_drained(MusicHandle* handle) {
    if (!handle || !handle->is_use_wasapi) return 1;
    if (!handle->is_eof) return 0;
    if (!handle->mutex3) {
        WASAPIHandle* w = handle->wasapi;
        if (!w || !w->client || InterlockedCompareExchange(&w->have_err, 0, 0) ||
            !InterlockedCompareExchange(&w->is_playing, 0, 0) ||
            InterlockedCompareExchange(&w->stoping, 0, 0) ||
            w->frame_count == 0) {
            return 1;
        }
        uint64_t needed = get_wasapi_drain_threshold(handle, w);
        LONG silent = InterlockedCompareExchange(&w->eof_silent_frames, 0, 0);
        return (silent >= 0 && (uint64_t)silent >= needed) ? 1 : 0;
    }
    DWORD mr = WaitForSingleObject(handle->mutex3, 10);
    if (mr != WAIT_OBJECT_0) {
        return 0;
    }
    int drained = 1;
    WASAPIHandle* w = handle->wasapi;
    if (w && w->client && !InterlockedCompareExchange(&w->have_err, 0, 0) &&
        InterlockedCompareExchange(&w->is_playing, 0, 0) &&
        !InterlockedCompareExchange(&w->stoping, 0, 0) &&
        w->frame_count > 0) {
        uint64_t needed = get_wasapi_drain_threshold(handle, w);
        LONG silent = InterlockedCompareExchange(&w->eof_silent_frames, 0, 0);
        drained = (silent >= 0 && (uint64_t)silent >= needed) ? 1 : 0;
    }
    ReleaseMutex(handle->mutex3);
    return drained;
}

DWORD WINAPI wasapi_loop(LPVOID handle) {
    MusicHandle* h = (MusicHandle*)handle;
    WASAPIHandle* w = h->wasapi;
    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool co_inited = SUCCEEDED(co_hr);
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
        if (InterlockedCompareExchange(&w->stoping, 0, 0)) break;
        if (InterlockedCompareExchange(&w->have_err, 0, 0)) break;
        DWORD re = WaitForSingleObject(w->eve, 50);
        if (InterlockedCompareExchange(&w->stoping, 0, 0)) break;
        if (re == WAIT_TIMEOUT) {
            continue;
        } else if (re == WAIT_OBJECT_0) {
            HRESULT hr = S_OK;
            uint32_t padding = 0;
            uint8_t* data = nullptr;
            uint32_t count = 0;
            DWORD flags = 0;
            if (h->is_exclusive) {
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
            if (hr == AUDCLNT_E_BUFFER_TOO_LARGE || hr == AUDCLNT_E_OUT_OF_ORDER) {
                continue;
            }
            DEAL_WASAPI_LOOP_ERROR(hr);
            if (!data) {
                continue;
            }
            if (InterlockedCompareExchange(&w->is_playing, 0, 0)) {
                if (w->is_24bit_packed) {
                    size_t total_samples = (size_t)count * (size_t)h->sdl_spec.channels;
                    size_t s32_bytes = total_samples * (size_t)h->target_format_pbytes;
                    if (w->pack_buf && s32_bytes <= w->pack_buf_size) {
                        SDL_callback((void*)handle, w->pack_buf, (int)s32_bytes);
                        const int32_t* src = (const int32_t*)w->pack_buf;
                        uint8_t* dst = data;
                        for (size_t i = 0; i < total_samples; i++) {
                            uint32_t s = (uint32_t)src[i];
                            dst[0] = (uint8_t)((s >> 8) & 0xFF);
                            dst[1] = (uint8_t)((s >> 16) & 0xFF);
                            dst[2] = (uint8_t)((s >> 24) & 0xFF);
                            dst += 3;
                        }
                    } else {
                        flags = AUDCLNT_BUFFERFLAGS_SILENT;
                    }
                } else {
                    SDL_callback((void*)handle, data, (int)((size_t)count * (size_t)h->target_format_pbytes * (size_t)h->sdl_spec.channels));
                }
                w->last_padding = w->frame_count;
            } else {
                flags = AUDCLNT_BUFFERFLAGS_SILENT;
            }
end:
            if (data) {
                if (!SUCCEEDED(hr = w->render->ReleaseBuffer(count, flags))) {
                    w->err = hr;
                    if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                        h->need_reinit_wasapi = 1;
                    }
                    InterlockedExchange(&w->have_err, 1);
                    break;
                }
            }
            if (InterlockedCompareExchange(&w->have_err, 0, 0)) {
                GET_WIN_ERROR(errmsg, w->err);
                av_log(NULL, AV_LOG_WARNING, "WASAPI render loop error: %s (0x%08lx).\n", errmsg.c_str(), (unsigned long)w->err);
                break;
            }
        } else {
            ret_code = FFMPEG_CORE_ERR_WAIT_MUTEX_FAILED;
            break;
        }
    }
    if (avrt) {
        AvRevertMmThreadCharacteristics(avrt);
    }
    if (co_inited) {
        CoUninitialize();
    }
    return ret_code;
}

void play_WASAPI_device(MusicHandle* handle, int play) {
    if (!handle || !handle->wasapi || !handle->wasapi->client) return;
    DWORD re = WaitForSingleObject(handle->mutex3, 3000);
    if (!handle->wasapi || !handle->wasapi->client) goto end;
    InterlockedExchange(&handle->wasapi->is_playing, play ? 1 : 0);
    if (play) {
        InterlockedExchange(&handle->wasapi->eof_silent_frames, 0);
        handle->wasapi->client->Start();
    } else {
        handle->wasapi->client->Stop();
    }
end:
    if (re == WAIT_OBJECT_0) ReleaseMutex(handle->mutex3);
}

REFERENCE_TIME get_WASAPI_buffer_time(REFERENCE_TIME min_device_preiord, int min_buffer_time) {
    REFERENCE_TIME mintime = (REFERENCE_TIME)min_buffer_time * 10000;
    REFERENCE_TIME times = mintime / min_device_preiord;
    if (mintime % min_device_preiord != 0) {
        times++;
    }
    return times * min_device_preiord;
}

int reinit_wasapi_output(MusicHandle* handle) {
    if (!handle) return FFMPEG_CORE_ERR_NULLPTR;
    if (handle->stoping) return FFMPEG_CORE_ERR_OK;
    std::wstring name;
    if (handle->mutex3) {
        DWORD mr = WaitForSingleObject(handle->mutex3, 3000);
        if (handle->wasapi && handle->wasapi->device_name) {
            name = handle->wasapi->device_name;
        }
        if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex3);
    } else if (handle->wasapi && handle->wasapi->device_name) {
        name = handle->wasapi->device_name;
    }
    int re = FFMPEG_CORE_ERR_OK;
    close_WASAPI_device(handle);
    if (handle->mutex3) {
        DWORD mr = WaitForSingleObject(handle->mutex3, 3000);
        position_data_list_clear(&handle->position_data);
        if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex3);
    } else {
        position_data_list_clear(&handle->position_data);
    }
    // 确保设备变化时能变化
    // TODO: 实现监听设备变化以获取更好的性能
    if (handle->wasapi_initialized) {
        uninit_WASAPI();
        handle->wasapi_initialized = 0;
    }
    {
        DWORD mr = handle->mutex ? WaitForSingleObject(handle->mutex, 3000) : WAIT_FAILED;
        if (handle->buffer) {
            av_audio_fifo_free(handle->buffer);
            handle->buffer = nullptr;
        }
        if (handle->filters_buffer) {
            av_audio_fifo_free(handle->filters_buffer);
            handle->filters_buffer = nullptr;
        }
        handle->filters_buffer_offset = 0;
        if (handle->swrac) swr_free(&handle->swrac);
        if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex);
    }
    if ((re = init_WASAPI())) {
        goto end;
    }
    handle->wasapi_initialized = 1;
    if ((re = open_WASAPI_device(handle, name.empty() ? nullptr : name.c_str(), true))) {
        goto end;
    }
    {
        DWORD mr = handle->mutex ? WaitForSingleObject(handle->mutex, 3000) : WAIT_FAILED;
#if NEW_CHANNEL_LAYOUT
        if ((re = swr_alloc_set_opts2(&handle->swrac, &handle->output_channel_layout, handle->target_format, handle->sdl_spec.freq, &handle->decoder->ch_layout, handle->decoder->sample_fmt, handle->decoder->sample_rate, 0, NULL))) {
            if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex);
            goto end;
        }
#else
        handle->swrac = swr_alloc_set_opts(NULL, handle->output_channel_layout, handle->target_format, handle->sdl_spec.freq, handle->decoder->channel_layout, handle->decoder->sample_fmt, handle->decoder->sample_rate, 0, NULL);
#endif
        if (!handle->swrac) {
            if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex);
            av_log(NULL, AV_LOG_FATAL, "Failed to allocate resample context.\n");
            re = FFMPEG_CORE_ERR_OOM;
            goto end;
        }
        set_mixing_opts(handle);
        if ((re = swr_init(handle->swrac)) < 0) {
            if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex);
            goto end;
        }
        if (!(handle->buffer = av_audio_fifo_alloc(handle->target_format, handle->sdl_spec.channels, 1))) {
            if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex);
            av_log(NULL, AV_LOG_FATAL, "Failed to allocate buffer.\n");
            re = FFMPEG_CORE_ERR_OOM;
            goto end;
        }
        handle->filters_buffer = av_audio_fifo_alloc(handle->target_format, handle->sdl_spec.channels, 1);
        if (!handle->filters_buffer) {
            if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex);
            re = FFMPEG_CORE_ERR_OOM;
            av_log(NULL, AV_LOG_FATAL, "Failed to allocate buffer for filters.\n");
            goto end;
        }
        if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex);
    }
    return re;
end:
    close_WASAPI_device(handle);
    if (handle->wasapi_initialized) {
        uninit_WASAPI();
        handle->wasapi_initialized = 0;
    }
    {
        DWORD mr = handle->mutex ? WaitForSingleObject(handle->mutex, 3000) : WAIT_FAILED;
        if (handle->buffer) {
            av_audio_fifo_free(handle->buffer);
            handle->buffer = nullptr;
        }
        if (handle->filters_buffer) {
            av_audio_fifo_free(handle->filters_buffer);
            handle->filters_buffer = nullptr;
        }
        handle->filters_buffer_offset = 0;
        if (handle->swrac) swr_free(&handle->swrac);
        if (mr == WAIT_OBJECT_0) ReleaseMutex(handle->mutex);
    }
    return re;
}
