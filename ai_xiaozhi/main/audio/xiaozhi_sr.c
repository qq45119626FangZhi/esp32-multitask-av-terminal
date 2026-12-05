#include "xiaozhi_sr.h"

#include "xiaozhi_common.h"

/* feed 数据的任务 */
void xiaozhi_sr_feed_task(void *arg);
/* fetch 数据的任务 */
void xiaozhi_sr_fetch_task(void *arg);

static const esp_afe_sr_iface_t *afe_handle = NULL;
esp_afe_sr_data_t *afe_data = NULL;

/* fetch 任务因下游 ringbuf 满而丢弃的音频帧计数，用于观察音频断裂程度 */
static uint32_t s_drop_frames = 0;

#define TAG "xiaozhi_sr"



void xiaozhi_sr_init(void)
{

  srmodel_list_t *models = esp_srmodel_init("model");
  afe_config_t *afe_config = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
  afe_config->vad_min_noise_ms = 1000; // 判断静默的最小延时时间
  afe_config->vad_min_speech_ms = 128; // 判断是否是人声的最短延时时间
  afe_config->vad_mode = VAD_MODE_1;   // 级别越高，对语音检测的音频数据要求越高，
  /* AFE 环形缓冲按“帧数”计（每帧约 1 KB）。
   * 之前误设 6*1024 帧（≈6 MB）来掩盖 ringbuff is full，实际只是把溢出的时间点推后；
   * 真正原因是 fetch 里 xRingbufferSend 用了 portMAX_DELAY，下游一满就把 fetch 卡死。
   * 这里改为 1024 帧（≈1 MB，约 30 秒余量），配合下面的超时丢帧即可。 */
  afe_config->afe_ringbuf_size = 1024;

  // 关闭一些硬件上本来就不支持的功能 免得出现反效果
  afe_config->aec_init = false; // 禁用回声消除
  afe_config->se_init = false;  // 禁用人声增强
  afe_config->ns_init = false;  // 禁用噪声消除

  // 提升了唤醒的灵敏度
  afe_config->wakenet_mode = DET_MODE_90;
  // 更多的内存分配到外部的sram里去
  afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

  afe_handle = esp_afe_handle_from_config(afe_config);
  afe_data = afe_handle->create_from_config(afe_config);

  // 注册任务
  /* 与编码/解码/WS 发送同一优先级：同级时间片轮转，避免高优先级把编码饿死 */
  xiaozhi_task_create(xiaozhi_sr_feed_task, "xiaozhi_sr_feed_task", XIAOZHI_STACK_32K, NULL, XIAOZHI_PRIO_AUDIO, NULL, 1);
  xiaozhi_task_create(xiaozhi_sr_fetch_task, "xiaozhi_sr_fetch_task", XIAOZHI_STACK_32K, NULL, XIAOZHI_PRIO_AUDIO, NULL, 1);
}

/* 麦克风电平（0~100），供首页语音波形显示。
 * 每喂一帧（约 30ms）更新一次，只算峰值，成本可忽略；不做任何阻塞/日志。 */
static volatile uint8_t s_mic_level = 0;

uint8_t xiaozhi_sr_mic_level(void)
{
  return s_mic_level;
}

/* 峰值 → 0~100：近场人声峰值常见 2000~10000，>8000 视为满格，
 * 小音量也能看出起伏（线性映射，不做平方根，避免额外运算）。 */
static void xiaozhi_sr_update_mic_level(const int16_t *pcm, int samples)
{
  int32_t peak = 0;
  for (int i = 0; i < samples; i++)
  {
    int32_t v = pcm[i];
    if (v < 0)
    {
      v = -v;
    }
    if (v > peak)
    {
      peak = v;
    }
  }
  uint32_t level = (uint32_t)peak * 100U / 8000U;
  if (level > 100U)
  {
    level = 100U;
  }
  s_mic_level = (uint8_t)level;
}

/* feed 数据的任务 */
void xiaozhi_sr_feed_task(void *arg)
{
  // 获取喂数据的chunk块大小
  int audio_chunksize = afe_handle->get_feed_chunksize(afe_data);
  // 获取喂数据的通道数量
  int feed_channel = afe_handle->get_feed_channel_num(afe_data);
  // 动态分配喂数据的缓冲区大小
  int16_t *i2s_buff = heap_caps_malloc(audio_chunksize * sizeof(int16_t) * feed_channel, MALLOC_CAP_SPIRAM);
  while (1)
  {
    // 问ES8311要数据
    xiaozhi_audio_record((uint8_t *)i2s_buff, audio_chunksize * sizeof(int16_t) * feed_channel);
    // 顺便算一次输入电平（约 480 个采样，几十微秒），供 UI 画波形
    xiaozhi_sr_update_mic_level(i2s_buff, audio_chunksize * feed_channel);
    afe_handle->feed(afe_data, i2s_buff);
  }
}

/* fetch 数据的任务 */
void xiaozhi_sr_fetch_task(void *arg)
{
  while (1)
  {
    // 通过fetch提取处理音频和语音活动检测的结果
    afe_fetch_result_t *result = afe_handle->fetch(afe_data);
    // 从SR的模型中提取的音频数据
    int16_t *processed_audio = result->data;
    // vad的语音状态， 1. SLIENCE  2. SPEECH
    vad_state_t vad_state = result->vad_state;
    // 唤醒的状态， 关心：WAKENET_DETECTED
    wakenet_state_t wakeup_state = result->wakeup_state;

    if (wakeup_state == WAKENET_DETECTED)
    {
      xiaozhi_handle.is_wakeup = true;
      // 初始化两个vad的状态
      xiaozhi_handle.vad_previous_state = VAD_SILENCE;
      xiaozhi_handle.vad_current_state = VAD_SILENCE;

      if (xiaozhi_handle.wakeup_callback != NULL)
      {
        xiaozhi_handle.wakeup_callback();
      }
    }

    if (xiaozhi_handle.is_wakeup)
    {
      xiaozhi_handle.vad_current_state = vad_state;
      // 判断vad的状态发生改变
      if (xiaozhi_handle.vad_current_state != xiaozhi_handle.vad_previous_state)
      {
        if (xiaozhi_handle.vad_change_callback != NULL)
        {
          xiaozhi_handle.vad_change_callback();
        }
      }
      // 更新上一次的状态
      xiaozhi_handle.vad_previous_state = xiaozhi_handle.vad_current_state;
    }

    /* 思考： 什么时候将数据放入至环形缓冲区
      1. 检测到被唤醒了
      2. 检测到人声
    */
    if (xiaozhi_handle.is_wakeup && xiaozhi_handle.vad_current_state == VAD_SPEECH)
    {

      // if vad cache is exists, please attach the cache to the front of processed_audio to avoid data loss
      // 注意：这里不能用 portMAX_DELAY —— 下游（编码器/WS）一慢就会把 fetch 卡死，
      // 导致 AFE 内部 ringbuf 被灌满（ringbuff is full）。语音流允许丢帧，超时即丢弃。
      if (result->vad_cache_size > 0)
      {
        // 如果有缓冲数据，就将缓冲数据也放入至环形缓冲区，注意：一定要在正常的处理音频之前放入
        if (xRingbufferSend(xiaozhi_handle.ring_buffer_sr2encoder_handle, result->vad_cache,
                            result->vad_cache_size, pdMS_TO_TICKS(20)) != pdTRUE)
        {
          s_drop_frames++;
        }
      }
      // 将PCM音频数据放入至sr2encoder的环形缓冲区
      if (xRingbufferSend(xiaozhi_handle.ring_buffer_sr2encoder_handle, processed_audio,
                          result->data_size, pdMS_TO_TICKS(20)) != pdTRUE)
      {
        s_drop_frames++;
        // 每 50 帧报一次，避免刷屏（WARN 级，INFO 会被编译期裁掉）
        if ((s_drop_frames % 50U) == 1U)
        {
          ESP_LOGW(TAG, "sr2encoder ringbuf full, dropped %u frames (audio gap)",
                   (unsigned)s_drop_frames);
        }
      }
    }
  }
}
