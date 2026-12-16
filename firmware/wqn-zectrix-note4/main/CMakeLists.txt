if(CONFIG_WQN_WORD_LANGUAGE_JAPANESE)
    set(word_fonts_source "ui/word_fonts_ja.c")
else()
    set(word_fonts_source "ui/word_fonts.c")
endif()

idf_component_register(
    SRCS
        "main.cpp"
        "runtime/ota_boot_state.cpp"
        "ai_feature.cpp"
        "ai_history.cpp"
        "ai_session.cpp"
        "agent_voice_pipe.cpp"
        "audio_capture.cpp"
        "audio_selftest.cpp"
        "audio_pcm_dump.cpp"
        "psram_task_stack.cpp"
        "button_input.cpp"
        "contract_fixtures.cpp"
        "device_ui.cpp"
        "diagnostics.cpp"
        "error_recorder.cpp"
        "i2c_bus_lock.cpp"
        "power_manager.cpp"
        "power/rtc_timekeep.cpp"
        "power/wake_controller.cpp"
        "pcf8563.cpp"
        "provision_manager.cpp"
        "runtime/storage_schema.cpp"
        "runtime/storage_preservation_boot.cpp"
        "runtime/storage_temp_file_lease.cpp"
        "runtime/storage_evidence.cpp"
        "runtime/storage_evidence_mode.cpp"
        "runtime/recovery_nvs_guard.cpp"
        "runtime/raw_flash_evidence.cpp"
        "runtime/evidence_transfer.cpp"
        "runtime/recovery_candidate.cpp"
        "runtime/recovery_candidate_stage.cpp"
        "runtime/recovery_install_material.cpp"
        "runtime/recovery_install_evidence.cpp"
        "runtime/recovery_candidate_journal.cpp"
        "runtime/recovery_candidate_checkpoint.cpp"
        "runtime/recovery_candidate_metadata.cpp"
        "runtime/recovery_word_context.cpp"
        "runtime/recovery_session_source.cpp"
        "runtime/bounded_word_eligibility.cpp"
        "runtime/recovery_journal.cpp"
        "runtime/recovery_journal_source.cpp"
        "runtime/recovery_reconstructed_candidate.cpp"
        "runtime/recovery_native_state.cpp"
        "runtime/recovery_material_policy.cpp"
        "runtime/recovery_pack_source.cpp"
        "runtime/recovery_content_binding.cpp"
        "runtime/recovery_descriptor_binding.cpp"
        "runtime/recovery_word_traversal.cpp"
        "runtime/pack_stream_path_lease.cpp"
        "runtime/memory_diagnostics.cpp"
        "runtime/wall_clock.cpp"
        "runtime/fault_diagnostics.cpp"
        "services/connectivity_service.cpp"
        "services/audio_service.cpp"
        "services/storage_service.cpp"
        "services/storage_recovery_service.cpp"
        "services/storage_recovery_export.cpp"
        "services/storage_recovery_receipts.cpp"
        "services/storage_recovery_verification.cpp"
        "services/storage_recovery_plan.cpp"
        "services/storage_recovery_candidate.cpp"
        "services/sync_service.cpp"
        "sse_chunk.cpp"
        "storage.cpp"
        "time_app.cpp"
        "ui/battery.cpp"
        "ui/clock.cpp"
        "ui/cloud_runner.cpp"
        "ui/persist_worker.cpp"
        "ui/storage_recovery_ui.cpp"
        "ui/diagnostics.cpp"
        "ui/graphics.cpp"
        "ui/ui_fonts.c"
        "${word_fonts_source}"
        "ui/navigation_model.cpp"
        "ui/home_model.cpp"
        "ui/navigation_view.cpp"
        "ui/ui_gates_selftest.cpp"
        "ui/markdown_layout.cpp"
        "ui/markdown_render.cpp"
        "ui/ai_text_layout.cpp"
        "ui/page_ai.cpp"
        "ui/ai_std_interaction.cpp"
        "ui/page_ai_agent.cpp"
        "ui/page_home.cpp"
        "ui/page_provisioning.cpp"
        "ui/provision_qr.cpp"
        "ui/page_settings.cpp"
        "ui/page_time.cpp"
        "ui/page_todo.cpp"
        "ui/page_word.cpp"
        "ui/seven_segment.cpp"
        "ui/text_wrappers.cpp"
        "ui/time_app_retention.cpp"
        "ui/todo_cloud.cpp"
        "ui/note_cloud.cpp"
        "ui/page_note.cpp"
        "ui/problem_cloud.cpp"
        "ui/page_problem.cpp"
        "ui/ui_input.cpp"
        "ui/ui_refresh.cpp"
        "ui/ui_render.cpp"
        "ui/ui_runtime.cpp"
        "ui/ui_state.cpp"
        "ui/ui_widgets.cpp"
        "ui/word_cloud.cpp"
        "ui_model.cpp"
        "wifi_manager.cpp"
        "note_pack.cpp"
        "note_cloud.cpp"
        "note_store.cpp"
        "note_app.cpp"
        "opencode_client.cpp"
        "opencode_session.cpp"
        "problem_pack.cpp"
        "problem_cloud.cpp"
        "problem_store.cpp"
        "problem_app.cpp"
        "word_pack.cpp"
        "word_app.cpp"
        "word_local_session.cpp"
        "word_study_store.cpp"
        "wqn_api.cpp"
        "wqn_api_stream.cpp"
        "flash_session.cpp"
        "stdpro_ws_transport.cpp"
    INCLUDE_DIRS "."
    REQUIRES
        recovery_usb
        driver
        esp_hw_support
        esp_http_server
        esp_system
        esp_timer
        app_update
        esp_adc
        esp_http_client
        esp_websocket_client
        esp_event
        esp_partition
        esp_netif
        esp_psram
        esp_rom
        esp_driver_usb_serial_jtag
        esp_wifi
        wqn_wifi_provision
        qr_code
        freertos
        json
        lwip
        mbedtls
        nvs_flash
        platform_note4
        power_runtime
        display_service
        device_protocol
        spi_flash
        spiffs
)

if(CONFIG_WQN_WIFI_STA_ENABLE AND NOT CONFIG_WQN_DEVICE_CONTROL_V3_ENABLE)
    message(FATAL_ERROR
        "WiFi-enabled firmware must use device-control v3; legacy /poll pairing returns HTTP 426")
endif()

# Intercept undefined SDK/application references across the NVS component
# boundary. PHY init/store share one object, so wrapping the PHY helper itself
# cannot protect its internal call. Normal boot and the storage owner retain
# the existing NVS API; boot recovery refuses all other readwrite opens.
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=nvs_open" "-Wl,--wrap=nvs_open_from_partition")

set(WQN_API_BASE "" CACHE STRING "Override the WQN ESP32 API base URL")
set(WQN_VOICE_WS_URL "" CACHE STRING "Override the full STD/PRO and Flash v2 WebSocket URL")

# [dev-diag] Build identity for the Dev info dialog (docs/development/DEV_DIAGNOSTICS.md §4.1).
# Both values are configure-time snapshots: a commit made after configure only
# shows up on the next reconfigure. Git absence (building from an export)
# degrades to "unknown". Deliberately separate from WQN_FIRMWARE_VERSION --
# that string feeds the sync image_id and the EPD frame signature and must not
# change on every commit.
execute_process(
    COMMAND git -C ${CMAKE_CURRENT_LIST_DIR}/../.. describe --always --dirty --abbrev=8
    OUTPUT_VARIABLE WQN_GIT_COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE WQN_GIT_COMMIT_RESULT
)
if(NOT WQN_GIT_COMMIT_RESULT EQUAL 0 OR NOT WQN_GIT_COMMIT)
    set(WQN_GIT_COMMIT "unknown")
endif()
# The release tooling pins this to the version's original timestamp so both
# machines report the same build time for the same version.
if(DEFINED ENV{WQN_BUILD_TIME} AND NOT "$ENV{WQN_BUILD_TIME}" STREQUAL "")
    set(WQN_BUILD_TIME "$ENV{WQN_BUILD_TIME}")
else()
    string(TIMESTAMP WQN_BUILD_TIME "%Y-%m-%d %H:%M" UTC)
endif()

# [release] Single source of truth for the firmware version: PROJECT_VER is set
# in the top-level CMakeLists.txt from WQN_RELEASE_VERSION. It feeds the sync
# image_id and the EPD frame signature, so it must not drift from the release
# record. main/config.h keeps an #ifndef fallback for standalone parsers.
idf_build_get_property(WQN_PROJECT_VER PROJECT_VER)

target_compile_definitions(
    ${COMPONENT_LIB}
    PRIVATE
        BOARD_TYPE=\"zectrix-s3-epaper-4.2\"
        BOARD_NAME=\"ZecTrix_Note4\"
        WQN_GIT_COMMIT=\"${WQN_GIT_COMMIT}\"
        WQN_BUILD_TIME=\"${WQN_BUILD_TIME}\"
        WQN_FIRMWARE_VERSION=\"${WQN_PROJECT_VER}\"
)

if(WQN_API_BASE)
    target_compile_definitions(
        ${COMPONENT_LIB}
        PRIVATE
            WQN_API_BASE=\"${WQN_API_BASE}\"
    )
endif()

if(WQN_VOICE_WS_URL)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE WQN_VOICE_WS_URL=\"${WQN_VOICE_WS_URL}\")
endif()
