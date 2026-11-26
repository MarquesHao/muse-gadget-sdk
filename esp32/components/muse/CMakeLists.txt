# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Muse: the voice companion UI that runs beside Home Link on boards with a
# display (CONFIG_MUSE_BOARD_*). Link-only builds register an empty component,
# except the Voice PE, which borrows the Hatch voice session.
#
# Requirements are resolved before Kconfig is known, so everything any board
# needs is listed unconditionally. Managed components (LVGL, codecs, BSPs) come
# from idf_component.yml, where rules keep them out of Link-only builds.
set(srcs)
set(embed)
if(CONFIG_MUSE_ENABLED)
    list(APPEND srcs
        "muse_app.c"
        "muse_board.c"
        "muse_console.c"
        "muse_state.c"
        "muse_standby_core.c"
        "muse_imu.c"
        "muse_battery.c"
        "muse_audio.c"
        "muse_pmu.c"
        "muse_input.c"
        "muse_voice.c"
        "muse_wake_core.c"
        "muse_meeting.c"
        "muse_adpcm.c"
        "muse_settings.c"
        "muse_text.c"
        "muse_lang.c"
        "muse_lang_zh.c"
        "muse_link.c"
        "muse_ble.c")
    list(APPEND srcs "muse_ui.c" "muse_menu.c" "muse_settings_ui.c" "muse_keypad.c" "muse_lv_mem.c" "muse_frames.c" "muse_gesture.c")
    # The frame face's embedded boot/fallback still (tools/gen_boot_still.py)
    # stands in for the committed no-still stub when a board-local one exists
    # here; this avatar/ is gitignored because the artwork is the board
    # owner's own, not the repository's to ship.
    file(GLOB boot_still CONFIGURE_DEPENDS "${COMPONENT_DIR}/avatar/muse_boot_still.c")
    if(boot_still)
        message(STATUS "Boot still: components/muse/avatar/muse_boot_still.c")
        list(APPEND srcs "avatar/muse_boot_still.c")
    else()
        list(APPEND srcs "muse_boot_still.c")
    endif()
    if(CONFIG_MUSE_HATCH)
        list(APPEND srcs "muse_chat.c" "muse_account_api.c" "muse_chat_session.cpp")
        list(APPEND embed "test_reply.mp3")   # muse_hatch_mp3_selftest
        if(CONFIG_MUSE_REALTIME_VOICE)
            list(APPEND srcs "muse_voice_call.cpp" "muse_voice_call_core.c")
        endif()
    else()
        list(APPEND srcs "muse_chat_link.c")   # text replies over Link's session
    endif()
    list(APPEND srcs "muse_chat_text.c")
    if(CONFIG_MUSE_CJK_FONT)
        list(APPEND srcs "fonts/muse_font_cjk_noto_16.c")   # captions' CJK fallback
    endif()
    if(CONFIG_MUSE_WAKE_SPIKE)
        list(APPEND srcs "muse_wakespike.c")   # bench-only wake-word spike
    endif()
    # The microfrontend sources are vendored verbatim from
    # pymicro-features 2.0.2 (the exact code that generated the
    # training/eval features); see microfrontend/ provenance in
    # muse_wakespike2.cpp. Shared by the bench spike and the shipped
    # wake feature. TFLite Micro itself is a managed component,
    # rule-gated in idf_component.yml.
    set(muse_microfrontend_srcs
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/kiss_fft_int16.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/fft.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/fft_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/filterbank.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/filterbank_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/frontend.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/frontend_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/log_lut.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/log_scale.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/log_scale_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/noise_reduction.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/noise_reduction_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/pcan_gain_control.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/pcan_gain_control_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/window.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/window_util.cc"
        "microfrontend/kissfft/kiss_fft.cc"
        "microfrontend/kissfft/tools/kiss_fftr.cc")
    if(CONFIG_MUSE_WAKE_SPIKE2)
        # Bench-only wake-word spike 2: microWakeWord tiny model.
        list(APPEND srcs "muse_wakespike2.cpp" ${muse_microfrontend_srcs})
    endif()
    if(CONFIG_MUSE_WAKE)
        # Seamless wake (the shipped feature): the same pipeline on
        # the live microphone, behind the settings/power/idle gate.
        list(APPEND srcs "muse_wake.cpp" ${muse_microfrontend_srcs})
    endif()
    if(CONFIG_MUSE_MEETUP)
        # Meeting upload (1123p): sealed segments archived to the
        # owner's VM over Link's daemon requests (POST /fs/write).
        list(APPEND srcs "muse_meetup.c")
    endif()
    # The character is the frame library (muse_frames.c) over a black
    # backing canvas; there is no procedural pixel renderer anymore
    # (removed 2026-11-23, Hugh: the pixel style goes entirely).
    if(CONFIG_MUSE_BOARD_WAVESHARE_S3_175C)
        list(APPEND srcs "boards/board_waveshare_s3_175c.c" "boards/muse_lcd_bands.c")
    elseif(CONFIG_MUSE_BOARD_WAVESHARE_S3_216)
        list(APPEND srcs "boards/board_waveshare_s3_216.c" "boards/muse_lcd_bands.c")
    elseif(CONFIG_MUSE_BOARD_AIPI)
        list(APPEND srcs "boards/board_aipi.c")
    elseif(CONFIG_MUSE_BOARD_SENSECAP_WATCHER)
        list(APPEND srcs "boards/board_sensecap_watcher.c" "boards/muse_lcd_bands.c" "muse_review.c")
        if(CONFIG_MUSE_WATCHER_CAMERA)
            list(APPEND srcs "boards/watcher_camera.c")
        endif()
    endif()
    if(CONFIG_MUSE_VIDEO)
        # Phone camera: decode and draw (muse_video), and the transports that feed it.
        list(APPEND srcs "muse_video.c" "muse_vdec.c" "muse_yuv.c")
        if(CONFIG_IDF_TARGET_ESP32S3)
            list(APPEND srcs "muse_yuv_pie.S")   # the S3's SIMD colour conversion
        elseif(CONFIG_IDF_TARGET_ESP32S31)
            list(APPEND srcs "muse_yuv_pie_s31.S")   # the same on the S31's SIMD (checked at first use)
        endif()
        if(CONFIG_MUSE_VIDEO_WIFI)
            list(APPEND srcs "muse_video_wifi.c" "muse_video_wire.c")
        endif()
    endif()
    # Shared core, independent of board selection. Keep it after the BSP so
    # Watcher's independently retained recovery markers keep their link order.
    if(CONFIG_MUSE_POWER_TEST)
        list(APPEND srcs "muse_power_test.c")
        if(CONFIG_MUSE_BOARD_WAVESHARE_S3_175C OR CONFIG_MUSE_BOARD_WAVESHARE_S3_216 OR CONFIG_MUSE_BOARD_AIPI)
            list(APPEND srcs "boards/board_power_test_generic.c")
        endif()
    endif()
elseif(CONFIG_HOMEHUB_VOICE)
    # The Voice PE board uses just the Hatch voice session; the project's main/
    # voice_muse_chat.c stands in for the Muse settings, Wi-Fi and Link hooks.
    list(APPEND srcs "muse_chat.c" "muse_account_api.c" "muse_chat_session.cpp" "muse_chat_text.c" "muse_text.c" "muse_wake_core.c")
    list(APPEND embed "test_reply.mp3")
    if(CONFIG_MUSE_REALTIME_VOICE)
        list(APPEND srcs "muse_voice_call.cpp" "muse_voice_call_core.c")
    endif()
endif()

set(muse_priv_requires
    esp_timer esp_driver_usb_serial_jtag esp_psram nvs_flash esp_pm esp_event esp_netif
    bt esp-tls mbedtls esp_app_format esp_http_client
    noise_core minimp3 muse_vstream tinyh264 libvpx_vp8
    esp_lcd esp_adc esp_driver_i2s esp_driver_ledc esp_driver_spi esp_driver_uart esp_wifi
    esp_driver_pcnt efuse
    # fatfs: the meeting recorder's FAT partition on internal flash
    # (muse_meeting.c). Requirements are resolved before Kconfig values
    # exist, so these can't depend on a config; only the code does.
    fatfs)
list(APPEND muse_priv_requires camera)
# The P4 camera's JPEG encoder; Kconfig is not loaded yet when requirements expand.
if(IDF_TARGET STREQUAL "esp32p4")
    list(APPEND muse_priv_requires esp_driver_jpeg)
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "."
    EMBED_FILES ${embed}
    LDFRAGMENTS "linker.lf"   # CONFIG_MUSE_STATIC_BUFFERS_IN_PSRAM
    WHOLE_ARCHIVE   # muse_lv_mem.c provides symbols only LVGL references
    REQUIRES esp_driver_gpio esp_driver_i2c
    PRIV_REQUIRES ${muse_priv_requires}
)

if(CONFIG_MUSE_WAKE_SPIKE2 OR CONFIG_MUSE_WAKE)
    # Vendored microfrontend include roots: the lib sources include
    # "tensorflow/lite/experimental/microfrontend/lib/*.h" verbatim,
    # and fft.h includes "kiss_fft.h" / "tools/kiss_fftr.h".
    target_include_directories(${COMPONENT_LIB} PRIVATE
        "${COMPONENT_DIR}/microfrontend"
        "${COMPONENT_DIR}/microfrontend/kissfft")
    # TFLite Micro's headers and lib: requirements are resolved
    # before Kconfig exists, so this cannot be a PRIV_REQUIRES;
    # link the (rule-gated) component here instead.
    idf_component_get_property(tflite_lib espressif__esp-tflite-micro COMPONENT_LIB)
    target_link_libraries(${COMPONENT_LIB} PRIVATE ${tflite_lib})
    # The frontend's *PopulateState helpers allocate their scratch
    # (~11.4 KB) with plain malloc/calloc, which lands in internal
    # RAM and starves the audio DMA setup. Rename just those calls
    # in just those files to the active build's PSRAM wrappers (in
    # muse_wakespike2.cpp or muse_wake.cpp); the vendored sources
    # stay untouched.
    if(CONFIG_MUSE_WAKE)
        set(muse_wake_malloc_fn muse_wake_psram_malloc)
        set(muse_wake_calloc_fn muse_wake_psram_calloc)
    else()
        set(muse_wake_malloc_fn muse_wake2_psram_malloc)
        set(muse_wake_calloc_fn muse_wake2_psram_calloc)
    endif()
    set_source_files_properties(
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/fft_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/filterbank_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/noise_reduction_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/pcan_gain_control_util.cc"
        "microfrontend/tensorflow/lite/experimental/microfrontend/lib/window_util.cc"
        PROPERTIES COMPILE_DEFINITIONS
        "malloc=${muse_wake_malloc_fn};calloc=${muse_wake_calloc_fn}")
endif()

if(CONFIG_MUSE_ENABLED)
    # LVGL spins forever on a failed assert unless LV_ASSERT_HANDLER is set,
    # which its Kconfig can't do. Abort, so the panic handler prints a backtrace
    # and reboots. PUBLIC reaches LVGL and every file that includes lvgl.h.
    idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
    target_compile_definitions(${lvgl_lib} PUBLIC
        "LV_ASSERT_HANDLER_INCLUDE=<stdlib.h>"
        "LV_ASSERT_HANDLER=abort()\;")
endif()
