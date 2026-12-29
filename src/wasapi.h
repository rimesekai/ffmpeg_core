#ifndef _MUSICPLAYER2_WASAPI_H
#define _MUSICPLAYER2_WASAPI_H
#include "core.h"
#ifdef __cplusplus
extern "C" {
#endif
#include <audioclient.h>
#include <mmdeviceapi.h>
typedef struct WASAPIDevice {
IMMDevice* device;
wchar_t* name;
} WASAPIDevice;
typedef struct WASAPIHandle {
IAudioClient* client;
IAudioRenderClient* render;
uint32_t frame_count;
HANDLE thread;
HRESULT err;
HANDLE eve;
/// 缓冲区长度（时间）
int64_t frame_pts;
/// 上一次padding（用来大致计算）
volatile uint32_t last_padding;
/// 目标设备的名字
wchar_t* device_name;
/// 24-bit packed 独占输出时复用的 S32 中转缓冲（零回调分配）
uint8_t* pack_buf;
size_t pack_buf_size;
int is_24bit_packed;
/// 跨线程状态标志（通过 Interlocked 原子访问）
volatile LONG is_playing;
volatile LONG have_err;
volatile LONG stoping;
/// EOF 且 FIFO 为空后已送入 WASAPI 的连续静音帧数
volatile LONG eof_silent_frames;
} WASAPIHandle;
void free_WASAPIHandle(WASAPIHandle* handle);
int init_WASAPI();
void uninit_WASAPI();
int create_WASAPIDevice(IMMDevice* device, WASAPIDevice** output);
void free_WASAPIDevice(WASAPIDevice* device);
/**
 * @brief 创建一个新的IMMDevice实例
 * @param src 源实例
 * @param out 新实例
 * @return 
*/
int copy_IMMDevice(IMMDevice* src, IMMDevice** out);
/**
 * @brief 获取设备
 * @param name 设备名称，如果为NULL返回默认设备
 * @param result 返回结果
 * @return 
*/
int get_Device(const wchar_t* name, IMMDevice** result);
/**
 * @brief 打开WASAPI设备
 * @param handle MusicHandle
 * @param name 设备名称
 * @return 
*/
int open_WASAPI_device(MusicHandle* handle, const wchar_t* name);
void close_WASAPI_device(MusicHandle* handle);
#if NEW_CHANNEL_LAYOUT
int32_t get_WASAPI_channel_mask(AVChannelLayout* channel_layout, int channels);
#else
int32_t get_WASAPI_channel_mask(int64_t channel_layout, int channels);
#endif
int format_is_pcm(enum AVSampleFormat fmt);
int get_format_info(AVCodecContext* context, WAVEFORMATEXTENSIBLE* format);
#define WASAPI_FORMAT_CHANGE_BITS 1
#define WASAPI_FORMAT_CHANGE_CHANNELS 2
#define WASAPI_FORMAT_CHANGE_SAMPLE_RATES 4
#define WASAPI_FORMAT_CHANGE_FORMAT 8
/**
 * @brief 检查client是否支持格式
 * @param client Client
 * @param exclusive 是否为独占模式
 * @param base 基础格式
 * @param result 支持的格式
 * @param change 哪些参数将被手动修改至默认值
 * @return 
*/
int check_format_supported(IAudioClient* client, int exclusive, WAVEFORMATEXTENSIBLE* base, WAVEFORMATEX** result, int change);
int init_wasapi_output(MusicHandle* handle, const char* device);
DWORD WINAPI wasapi_loop(LPVOID handle);
void play_WASAPI_device(MusicHandle* handle, int play);
/**
 * @brief 更新WASAPI尾缓冲排空计数（仅由音频回调在持有保护锁时调用）
 * @param handle MusicHandle
 * @param frames 本次回调帧数
 * @param is_eof_silence 1表示EOF且FIFO为空后的纯静音帧，0表示重置计数
*/
void wasapi_update_drain_state(MusicHandle* handle, uint32_t frames, int is_eof_silence);
/**
 * @brief 检查WASAPI硬件缓冲区在EOF后是否已排空
 * @param handle MusicHandle
 * @return 1表示已排空（或非WASAPI/未播放/出错），0表示仍在播放尾缓冲
*/
int is_wasapi_drained(MusicHandle* handle);
/**
 * @brief 获取独占模式缓冲区大小
 * @param min_device_preiord 最小设备时间（单位：100ns）
 * @param min_buffer_time 最小缓冲区时间（单位：ms）
 * @return 缓冲区长度（单位：100ns）
*/
REFERENCE_TIME get_WASAPI_buffer_time(REFERENCE_TIME min_device_preiord, int min_buffer_time);
int reinit_wasapi_output(MusicHandle* handle);
#ifdef __cplusplus
}
#endif
#endif
