#include "xiaozhi_audio_encoder.h"

#include "xiaozhi_common.h"

/* 编码器的任务 */
void xiaozhi_audio_encoder_task(void *pvParameters);

#define TAG "xiaozhi_audio_encoder"

/* 从 sr2encoder 凑满一帧 PCM 的等待上限（ms）：
 * 超时说明本句语音已结束，手里不足一帧的残留直接丢弃，避免与下一句拼接。
 * ! 不超时的话只能写 portMAX_DELAY，一旦取到 0 字节 remain_size 就不减小 -> 死循环。 */
#define XIAOZHI_ENC_RECV_TIMEOUT_MS 100

/* 向 encoder2ws 投递编码结果的等待上限（ms）：
 * 用 portMAX_DELAY 时 WS 一卡住编码任务就永久停摆，sr2encoder 灌满后开始丢音频。 */
#define XIAOZHI_ENC_SEND_TIMEOUT_MS 100

esp_audio_enc_handle_t encoder_handle = NULL;
int input_pcm_size = 0;
int output_opus_size = 0;
uint8_t *input_pcm_data = NULL;
uint8_t *output_opus_data = NULL;
void xiaozhi_audio_encoder_init(void)
{
  esp_opus_enc_config_t opus_cfg = {
      .sample_rate = ESP_AUDIO_SAMPLE_RATE_16K,
      .channel = ESP_AUDIO_MONO,
      .bits_per_sample = ESP_AUDIO_BIT16,
      .bitrate = 32000, // 比特率的快慢决定了音频质量，比特率越高占用CPU的资源越多
      .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS,
      .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,
      .complexity = 5,     // 编码器的复杂程度， 复杂程度越高，转换的opus音频质量越高  0 ~ 10
      .enable_fec = false, // 前向纠错
      .enable_dtx = false,
      .enable_vbr = false, // 可变比特率  提高传递的效率， 但是严重占用CPU的资源
  };

  // ! 以下每一步都必须判失败：句柄为空 / 帧长为 0 / 缓冲为空时
  // ! esp_opus_enc_process 会直接跑进 opus 内部读空指针，表现为崩溃在 opus_encode_* 里
  esp_audio_err_t ret = esp_opus_enc_open(&opus_cfg, sizeof(opus_cfg), &encoder_handle);
  if (ret != ESP_AUDIO_ERR_OK || encoder_handle == NULL)
  {
    ESP_LOGE(TAG, "opus enc open failed: ret=%d handle=%p", (int)ret, encoder_handle);
    encoder_handle = NULL;
    return;
  }

  ret = esp_opus_enc_get_frame_size(encoder_handle, &input_pcm_size, &output_opus_size);
  if (ret != ESP_AUDIO_ERR_OK || input_pcm_size <= 0 || output_opus_size <= 0)
  {
    ESP_LOGE(TAG, "get frame size failed: ret=%d in=%d out=%d", (int)ret, input_pcm_size, output_opus_size);
    esp_opus_enc_close(encoder_handle);
    encoder_handle = NULL;
    return;
  }

  // 为encoder输入和输出分配内存
  input_pcm_data = heap_caps_malloc(input_pcm_size, MALLOC_CAP_SPIRAM);
  output_opus_data = heap_caps_malloc(output_opus_size, MALLOC_CAP_SPIRAM);
  if (input_pcm_data == NULL || output_opus_data == NULL)
  {
    ESP_LOGE(TAG, "buffer alloc failed: in=%d out=%d", input_pcm_size, output_opus_size);
    free(input_pcm_data);
    free(output_opus_data);
    input_pcm_data = NULL;
    output_opus_data = NULL;
    esp_opus_enc_close(encoder_handle);
    encoder_handle = NULL;
    return;
  }

  // 注册编码器的任务
  xiaozhi_task_create(xiaozhi_audio_encoder_task, "xiaozhi_audio_encoder_task", XIAOZHI_STACK_32K, NULL, XIAOZHI_PRIO_AUDIO, NULL, 1);
}

/* 编码器的任务 */
void xiaozhi_audio_encoder_task(void *pvParameters)
{
  // 初始化失败时句柄/缓冲都为空，此时进 opus 内部就是解引用空指针
  if (encoder_handle == NULL || input_pcm_data == NULL || output_opus_data == NULL ||
      input_pcm_size <= 0 || output_opus_size <= 0)
  {
    ESP_LOGE(TAG, "encoder not ready (handle=%p in=%d out=%d)", encoder_handle, input_pcm_size, output_opus_size);
    vTaskDelete(NULL);
    return;
  }

  esp_audio_enc_in_frame_t in_frame = {
        .buffer = input_pcm_data,
        .len = input_pcm_size,
    };
    esp_audio_enc_out_frame_t out_frame = {
        .buffer = output_opus_data,
        .len = output_opus_size,
    };
    uint32_t recv_incomplete = 0; // 累计：凑不满一帧被丢弃的次数
    uint32_t send_drop = 0;       // 累计：encoder2ws 满导致丢弃的编码帧数

    while (1) {
        // 从环形缓冲区中获取数据
        /* 环形缓冲区的情况
          1. 0
          2. >= maxSize
          3. >0 && < maxSize
        */
        size_t remain_size = in_frame.len;
        uint8_t *temp_pointer = in_frame.buffer;
        bool incomplete = false;
        while (remain_size > 0) {
            size_t rev_size = 0;
            // xRingbufferReceiveUpTo放行情况： 1. 超时  2. 取到了maxSize的数据  3. 取到了数据，但是<maxSize的数据
            void *rev_pointer = xRingbufferReceiveUpTo(xiaozhi_handle.ring_buffer_sr2encoder_handle, &rev_size, pdMS_TO_TICKS(XIAOZHI_ENC_RECV_TIMEOUT_MS), remain_size);

            // ! 必须判空、判 0：rev_size 为 0 时 remain_size 不减小，会无限空转独占 CPU（触发 IDLE 任务看门狗）；
            // ! 而 memcpy/ReturnItem 对 NULL 都是未定义行为
            if (rev_pointer == NULL || rev_size == 0) {
                if (rev_pointer != NULL) {
                    vRingbufferReturnItem(xiaozhi_handle.ring_buffer_sr2encoder_handle, rev_pointer);
                }
                incomplete = true;
                break;
            }

            memcpy(temp_pointer, rev_pointer, rev_size);
            temp_pointer += rev_size;
            remain_size -= rev_size;

            // ! 释放环形缓冲区的数据
            vRingbufferReturnItem(xiaozhi_handle.ring_buffer_sr2encoder_handle, rev_pointer);
        }

        // 本句语音结束（VAD 转静音）时手里不足一帧的残留直接丢弃：
        // 若留着，会和下一句开头的 PCM 拼在一起，造成错位与句首杂音
        if (incomplete) {
            recv_incomplete++;
            if ((recv_incomplete % 50U) == 1U) {
                // ESP_LOGW(TAG, "pcm frame incomplete, dropped %u times", (unsigned)recv_incomplete);
            }
            continue;
        }

        // 开始编码：必须先清零 encoded_bytes，编码失败时不能带着上一帧的字节数把旧数据发出去
        out_frame.encoded_bytes = 0;
        esp_audio_err_t ret = esp_opus_enc_process(encoder_handle, &in_frame, &out_frame);
        if (ret != ESP_AUDIO_ERR_OK || out_frame.encoded_bytes == 0) {
            // ESP_LOGW(TAG, "encode failed: ret=%d bytes=%u", (int)ret, (unsigned)out_frame.encoded_bytes);
            continue;
        }

        // 将编码之后的opus数据放入至encoder2ws环形缓冲区    out_frame.encoded_bytes是实际编码的字节数
        if (xRingbufferSend(xiaozhi_handle.ring_buffer_encoder2ws_handle, out_frame.buffer, out_frame.encoded_bytes, pdMS_TO_TICKS(XIAOZHI_ENC_SEND_TIMEOUT_MS)) != pdTRUE) {
            send_drop++;
            if ((send_drop % 20U) == 1U) {
                // ESP_LOGW(TAG, "encoder2ws full, dropped %u frames", (unsigned)send_drop);
            }
        }
    }
}