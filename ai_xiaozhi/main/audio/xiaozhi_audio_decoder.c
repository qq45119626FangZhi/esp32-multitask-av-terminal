#include "xiaozhi_audio_decoder.h"

#include "xiaozhi_common.h"
#include "esp_log.h"

static const char *TAG = "xiaozhi_dec";

/* 解码器的任务 */
void xiaozhi_audio_decoder_task(void *pvParameters);

esp_audio_dec_handle_t decoder_handle;
void xiaozhi_audio_decoder_init(void)
{
  esp_opus_dec_cfg_t opus_cfg = {
      .sample_rate = ESP_AUDIO_SAMPLE_RATE_16K,
      .channel = ESP_AUDIO_MONO,
      .frame_duration = ESP_OPUS_DEC_FRAME_DURATION_60_MS,
      .self_delimited = false, // 用于处理多种音频数据的
  };
  esp_opus_dec_open(&opus_cfg, sizeof(opus_cfg), &decoder_handle);

  // 注册解码器的任务：与其余语音任务同级，靠时间片轮转
  xiaozhi_task_create(xiaozhi_audio_decoder_task, "xiaozhi_audio_decoder_task", XIAOZHI_STACK_32K, NULL, XIAOZHI_PRIO_AUDIO, NULL, 1);
}

#define XIAOZHI_DEC_PCM_BUF_SZ (8 * 1024)

/* 解码器的任务 */
void xiaozhi_audio_decoder_task(void *pvParameters)
{
  esp_audio_dec_in_raw_t in_frame = {0};
  esp_audio_dec_out_frame_t out_frame = {0};
  esp_audio_dec_info_t aud_info;

  out_frame.buffer = heap_caps_malloc(XIAOZHI_DEC_PCM_BUF_SZ, MALLOC_CAP_SPIRAM);
  out_frame.len = XIAOZHI_DEC_PCM_BUF_SZ;
  if (out_frame.buffer == NULL)
  {
    ESP_LOGE(TAG, "pcm buf alloc failed");
    vTaskDelete(NULL);
    return;
  }

  while (1)
  {
    // 从ws2decoder的环形缓冲区中提取数据（xRingbufferReceive 需要 size_t*，故用临时变量中转）
    size_t item_size = 0;
    void *rev_pointer = xRingbufferReceive(xiaozhi_handle.ring_buffer_ws2decoder_handle, &item_size, portMAX_DELAY);
    if (rev_pointer == NULL)
    {
      // 环形缓冲区被删除/超时：让出 CPU，避免空转
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    in_frame.buffer = (uint8_t *)rev_pointer;
    in_frame.len = (uint32_t)item_size;
    in_frame.consumed = 0;

    while (in_frame.len > 0)
    {
      // 开始解码
      out_frame.decoded_size = 0;
      esp_audio_err_t ret = esp_opus_dec_decode(decoder_handle, &in_frame, &out_frame, &aud_info);

      // ! ret 为错误码或 consumed 为 0 时必须跳出，否则 len 永不减小 -> 死循环独占 CPU，触发 IDLE 任务看门狗
      if (ret != ESP_AUDIO_ERR_OK || in_frame.consumed == 0)
      {
        ESP_LOGW(TAG, "decode stop: ret=%d consumed=%u left=%u", (int)ret,
                 (unsigned)in_frame.consumed, (unsigned)in_frame.len);
        break;
      }

      // 将解码以后的数据交给ES8311播放
      if (out_frame.decoded_size > 0)
      {
        xiaozhi_audio_play(out_frame.buffer, out_frame.decoded_size);
      }

      in_frame.buffer += in_frame.consumed;
      in_frame.len -= in_frame.consumed;
    }

    // ! 释放环形缓冲区
    vRingbufferReturnItem(xiaozhi_handle.ring_buffer_ws2decoder_handle, rev_pointer);
  }
}