idf_component_register(
  SRCS 
    "main.c"
    "common/xiaozhi_common.c"
    "app/xiaozhi_appmode.c"
    "doorbell/xiaozhi_doorbell.c"
    "storage/xiaozhi_sdcard.c"
    "storage/xiaozhi_recorder.c"
    "ota/xiaozhi_ota.c"
    "camera/xiaozhi_camera.c"
    "display/xiaozhi_camview.c"
    "display/xiaozhi_camstamp.c"
    "display/xiaozhi_lcd.c"
    "display/xiaozhi_lvgl.c"
    "led/xiaozhi_led.c"
    "adc_button/adc_button.c"
    "internet/xiaozhi_wifi.c"
    "internet/xiaozhi_active.c"
    "internet/xiaozhi_time.c"
    "internet/xiaozhi_ws.c"
    "internet/xiaozhi_http.c"
    "internet/xiaozhi_net.c"
    "audio/xiaozhi_audio.c"
    "audio/xiaozhi_audio_encoder.c"
    "audio/xiaozhi_audio_decoder.c"
    "audio/xiaozhi_sr.c"
    
  INCLUDE_DIRS 
    "."
    "app"
    "doorbell"
    "storage"
    "ota"
    "camera"
    "display"
    "led"
    "adc_button"
    "internet"
    "common"
    "audio"
    "vol_iot_desc"
    
  # image.jpg 已随 xiaozhi_lcd_show_image() 一起删除（全项目无调用，省 43.7 KB flash）
  )

# ---------------------------------------------------------------------------
# esp-dl 编译期算子裁剪（包体积优化 P0，2026-11-28）
#
# esp-dl 默认编译全部 77 个算子/内核（DL_COMPILE_ALL），其中 ModuleCreator 注册表
# 187 KB + conv 汇编核约 435 KB。但本工程唯一的 ESP-DL 消费者是 esp-sr 的 wakenet10
# 驱动（wakenetx.cpp -> dl::Model），而实际启用的是 wakenet9（走 esp-sr 自带 dl_lib，
# 不创建 dl::Model）—— 整条 NN 链在运行时是死代码。
# 这里用 compile_req.yml 只保留链接期真正需要的算子，其余算子与内核不编不链。
# 以后换用 ESP-DL flatbuffer 模型时，记得把该模型的 op_type 补进 req 文件（见文件内注释）。
# ---------------------------------------------------------------------------
idf_build_get_property(_xz_build_components BUILD_COMPONENTS)
if("espressif__esp-dl" IN_LIST _xz_build_components)
    idf_component_get_property(_xz_espdl_dir espressif__esp-dl COMPONENT_DIR)
elseif("esp-dl" IN_LIST _xz_build_components)
    idf_component_get_property(_xz_espdl_dir esp-dl COMPONENT_DIR)
endif()
if(_xz_espdl_dir)
    include(${_xz_espdl_dir}/cmake/compile_register.cmake)
    esp_dl_compile_add_yml("${CMAKE_CURRENT_LIST_DIR}/esp-dl.compile_req.yml")
else()
    message(WARNING "esp-dl component not found, skip compile_req trimming")
endif()
