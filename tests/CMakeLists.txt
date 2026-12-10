add_executable(bgmedia_tests
    test_main.cpp
    test_audio.cpp
    test_prefix_wav.cpp
    test_readiness_coordinator.cpp
    test_streaming_mock_render.cpp
    test_engine_window_pcm_parity.cpp
    test_bounded_wav_window_render.cpp
    test_absolute_pcm_window_view.cpp
    test_p6i_wav_ready_render_integration.cpp
    test_reordered_wav_readiness.cpp
    test_p6k_engine_slice_experiment.cpp
    test_p6l_short_crossfade_completion.cpp
    test_pcm_coverage.cpp
    test_analysis.cpp
    test_global_analysis_experiment.cpp
    test_cache.cpp
    test_sync.cpp
    test_choreography.cpp
    test_motion.cpp
    test_timeline.cpp
    test_warp.cpp
    test_musical_sync.cpp
    test_vrm.cpp
    test_retarget.cpp
    test_dance.cpp
    test_motion32.cpp
    test_quality.cpp
    test_spatial.cpp
    test_spring.cpp
    test_intent.cpp
    test_wrist_planner.cpp
    test_elbow_solver.cpp
    test_soft_ik.cpp
    test_triangle.cpp
    test_alive.cpp
    test_beat_clock.cpp
    test_mix.cpp
    test_mix_cue_hints.cpp
    test_dsp_window_coverage.cpp
    test_feature_parity_experiment.cpp
    test_ui.cpp
    test_wave.cpp
    test_wave_real.cpp
)
target_link_libraries(bgmedia_tests PRIVATE
    bgmedia_core
    bgmedia_rig
    bgmedia_test_signals
)
if(TARGET bgmedia_miniaudio)
    target_sources(bgmedia_tests PRIVATE
        test_flac_window_experiment.cpp
        test_bounded_wav_handoff_null.cpp
        test_miniaudio_stop.cpp
        test_mp3_window_experiment.cpp
    )
    target_include_directories(bgmedia_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/third_party/miniaudio)
    target_link_libraries(bgmedia_tests PRIVATE bgmedia_miniaudio)
    target_compile_definitions(bgmedia_tests PRIVATE BGMEDIA_HAVE_MINIAUDIO=1)
endif()
if(TARGET bgmedia_wave_opus)
    target_link_libraries(bgmedia_tests PRIVATE bgmedia_wave_opus)
    target_compile_definitions(bgmedia_tests PRIVATE BGMEDIA_HAVE_WAVE_OPUS=1)
endif()
if(TARGET bgmedia_wave_webrtc)
    target_link_libraries(bgmedia_tests PRIVATE bgmedia_wave_webrtc)
    target_compile_definitions(bgmedia_tests PRIVATE BGMEDIA_HAVE_WAVE_WEBRTC=1)
    if(TARGET bgmedia_wave_p2p_peer)
        add_dependencies(bgmedia_tests bgmedia_wave_p2p_peer)
        target_compile_definitions(bgmedia_tests PRIVATE
            BGMEDIA_WAVE_P2P_PEER_EXE="$<TARGET_FILE:bgmedia_wave_p2p_peer>")
    endif()
endif()
if(TARGET bgmedia_vox)
    target_sources(bgmedia_tests PRIVATE
        test_vox.cpp
        test_vox_transcribe.cpp
        test_vox_stream.cpp
        test_vox_aec_benchmark.cpp
    )
    target_link_libraries(bgmedia_tests PRIVATE bgmedia_vox)
    target_compile_definitions(bgmedia_tests PRIVATE BGMEDIA_HAVE_VOX=1)
    # With the optional ASR adapter the whisper factory lives in it, so the C ABI
    # test resolves bgm_vox_whisper_create there instead of the NoBackend stub.
    if(TARGET bgmedia_vox_whisper)
        target_link_libraries(bgmedia_tests PRIVATE bgmedia_vox_whisper)
        target_compile_definitions(bgmedia_tests PRIVATE BGMEDIA_HAVE_VOX_WHISPER=1)
    endif()
endif()

if(TARGET bgmedia_miniaudio)
    add_test(NAME bgmedia.miniaudio_stop COMMAND bgmedia_tests miniaudio_stop.)
    set_tests_properties(bgmedia.miniaudio_stop PROPERTIES
        TIMEOUT 15
        LABELS "unit"
    )
endif()
target_include_directories(bgmedia_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/motion3 ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/apps/desktop)
target_compile_definitions(bgmedia_tests PRIVATE
    BGMEDIA_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
    BGMEDIA_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)
target_compile_options(bgmedia_tests PRIVATE ${BGMEDIA_WARNING_FLAGS})
if(MSVC)
    target_compile_definitions(bgmedia_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()

foreach(test_name audio analysis cache pcm_coverage readiness_coordinator sync choreography motion timeline warp sync31 vrm retarget dance motion32 quality spatial spring intent planner elbow soft_ik triangle alive beat_clock mix ui wave)
    add_test(NAME bgmedia.${test_name} COMMAND bgmedia_tests ${test_name}.)
    set_tests_properties(bgmedia.${test_name} PROPERTIES
        TIMEOUT 120
        LABELS "unit"
    )
endforeach()

if(TARGET bgmedia_miniaudio)
    add_test(NAME bgmedia.bounded_wav_handoff_null
             COMMAND bgmedia_tests audio.bounded_wav_handoff_null.)
    set_tests_properties(bgmedia.bounded_wav_handoff_null PROPERTIES
        TIMEOUT 20
        LABELS "integration"
        SKIP_REGULAR_EXPRESSION "BGMEDIA_NULL_BACKEND_SKIPPED"
    )
endif()

add_test(NAME bgmedia.absolute_pcm_window_view
    COMMAND bgmedia_tests audio.absolute_pcm_view_)
set_tests_properties(bgmedia.absolute_pcm_window_view PROPERTIES
    TIMEOUT 120
    LABELS "unit"
)

if(TARGET bgmedia_vox)
    add_test(NAME bgmedia.vox COMMAND bgmedia_tests vox.)
    set_tests_properties(bgmedia.vox PROPERTIES TIMEOUT 120 LABELS "unit")
    add_test(NAME bgmedia.vox_transcribe COMMAND bgmedia_tests vox_transcribe.)
    set_tests_properties(bgmedia.vox_transcribe PROPERTIES TIMEOUT 120 LABELS "unit")
endif()

if(TARGET bgmedia_wave_opus OR TARGET bgmedia_wave_webrtc)
    add_test(NAME bgmedia.wave_real COMMAND bgmedia_tests wave_real.)
    set_tests_properties(bgmedia.wave_real PROPERTIES
        TIMEOUT 120
        LABELS "integration"
    )
endif()
