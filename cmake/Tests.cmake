function(tompouce_test name)
    add_executable(test_${name} tests/test_${name}.c)
    set_target_properties(test_${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    # Assertions also execute setup in these harnesses; Release must retain them.
    target_compile_options(test_${name} PRIVATE -UNDEBUG)
    target_link_libraries(test_${name} PRIVATE tompouce_core)
    if(NOT name STREQUAL "terminal_render")
        add_test(NAME ${name} COMMAND test_${name})
        set_tests_properties(${name} PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120)
    endif()
endfunction()
foreach(name ai websamp editor terminal_render clipboard javascript dsp examples csound js_worker rational signal_wave
        audio audio_performance prep_profile prep_deadlines prep_cpu stretch convolution_prepare room duck_onset terminal_graphics audio_output native_synth live_sliders user_sounds midi gm_webaudiofont mcp_security websamp_security lv2 lv2_worker live_lv2 carla_host collab_proto collab_limits collab_doc collab_clock scheduler_collab songfile)
    tompouce_test(${name})
endforeach()
target_include_directories(test_collab_limits PRIVATE director)
target_compile_definitions(test_collab_doc PRIVATE
    "TOMPOUCE_COLLAB_JS=\"${CMAKE_CURRENT_SOURCE_DIR}/js/dist/collab.js\""
    "TOMPOUCE_COLLAB_SYNC_TEST=\"${CMAKE_CURRENT_SOURCE_DIR}/js/test-collab-sync.mjs\"")
# Loopback integration against a real director. Needs libsodium for the
# scripted clients' Ed25519 auth; skips at runtime when no director binary
# is present (TOMPOUCE_DIRECTOR_BIN overrides the path).
pkg_check_modules(TEST_SODIUM QUIET IMPORTED_TARGET libsodium>=1.0.20)
if(TEST_SODIUM_FOUND)
    add_executable(test_collab_loopback tests/test_collab_loopback.c)
    set_target_properties(test_collab_loopback PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_collab_loopback PRIVATE -UNDEBUG)
    target_link_libraries(test_collab_loopback PRIVATE tompouce_core PkgConfig::TEST_SODIUM)
    if(TARGET tompouce-director)
        add_dependencies(test_collab_loopback tompouce-director)
        target_compile_definitions(test_collab_loopback PRIVATE "TOMPOUCE_DIRECTOR_BIN=\"$<TARGET_FILE:tompouce-director>\"")
    endif()
    # Impaired-path matrix: scripted clients route through netem_proxy.py.
    target_compile_definitions(test_collab_loopback PRIVATE
        "TOMPOUCE_PYTHON_BIN=\"${Python3_EXECUTABLE}\""
        "TOMPOUCE_NETEM_PROXY=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/netem_proxy.py\"")
    add_test(NAME collab_loopback COMMAND test_collab_loopback)
    set_tests_properties(collab_loopback PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120)
    # Blob HTTP endpoint (PUT/GET with resume-token bearer auth). Same
    # harness needs as loopback: real director binary, libsodium auth.
    add_executable(test_blob_http tests/test_blob_http.c)
    set_target_properties(test_blob_http PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_blob_http PRIVATE -UNDEBUG)
    target_link_libraries(test_blob_http PRIVATE tompouce_core PkgConfig::TEST_SODIUM)
    if(TARGET tompouce-director)
        add_dependencies(test_blob_http tompouce-director)
        target_compile_definitions(test_blob_http PRIVATE "TOMPOUCE_DIRECTOR_BIN=\"$<TARGET_FILE:tompouce-director>\"")
    endif()
    add_test(NAME blob_http COMMAND test_blob_http)
    set_tests_properties(blob_http PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120)
else()
    message(STATUS "collab_loopback: skipped, libsodium not found")
endif()
if(WITH_COLLAB)
    tompouce_test(collab_transport)
    tompouce_test(collab_cap)
    tompouce_test(collab_room)
    tompouce_test(collab_crypto)
    tompouce_test(collab_samples)
    tompouce_test(collab_flow)
    tompouce_test(collab_lan)
    set_tests_properties(collab_lan PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)
    # Dedicated mDNS/UDP discovery parser fuzz. The test includes
    # collab_lan.c so the static DNS readers and parsers are reached
    # directly; it must not also link tompouce_core.
    add_executable(test_collab_lan_fuzz tests/test_collab_lan_fuzz.c)
    set_target_properties(test_collab_lan_fuzz PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_collab_lan_fuzz PRIVATE -UNDEBUG)
    target_include_directories(test_collab_lan_fuzz PRIVATE include)
    target_link_libraries(test_collab_lan_fuzz PRIVATE
        PkgConfig::LIBCJSON m)
    add_test(NAME collab_lan_fuzz COMMAND test_collab_lan_fuzz)
    set_tests_properties(collab_lan_fuzz PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120)
    add_executable(test_collab_lan_fuzz_sanitize EXCLUDE_FROM_ALL
        tests/test_collab_lan_fuzz.c)
    set_target_properties(test_collab_lan_fuzz_sanitize PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_collab_lan_fuzz_sanitize PRIVATE
        -UNDEBUG -O1 -g -fsanitize=address,undefined
        -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    target_link_options(test_collab_lan_fuzz_sanitize PRIVATE
        -fsanitize=address,undefined)
    target_include_directories(test_collab_lan_fuzz_sanitize PRIVATE include)
    target_link_libraries(test_collab_lan_fuzz_sanitize PRIVATE
        PkgConfig::LIBCJSON m)
    add_custom_target(test-lan-fuzz-sanitize
        COMMAND "${CMAKE_COMMAND}" -E env
            "ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:quarantine_size_mb=1"
            "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
            $<TARGET_FILE:test_collab_lan_fuzz_sanitize>
        DEPENDS test_collab_lan_fuzz_sanitize
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    add_executable(test_collab_flok tests/test_collab_flok.c)
    set_target_properties(test_collab_flok PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_collab_flok PRIVATE -UNDEBUG)
    target_link_libraries(test_collab_flok PRIVATE tompouce_core)
    add_test(NAME collab_flok COMMAND "${Python3_EXECUTABLE}"
        tests/test_collab_flok.py)
    set_tests_properties(collab_flok PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 60
        ENVIRONMENT "TOMPOUCE_FLOK_BINARY=$<TARGET_FILE:test_collab_flok>")
    add_test(NAME collab_flok_real COMMAND "${Python3_EXECUTABLE}"
        tests/test_collab_flok_real.py)
    set_tests_properties(collab_flok_real PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 60
        SKIP_RETURN_CODE 77
        ENVIRONMENT "TOMPOUCE_FLOK_BINARY=$<TARGET_FILE:test_collab_flok>")
    add_test(NAME collab_flok_tui COMMAND "${Python3_EXECUTABLE}"
        tests/test_collab_flok_tui.py)
    set_tests_properties(collab_flok_tui PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 60
        SKIP_RETURN_CODE 77
        ENVIRONMENT "TOMPOUCE_TEST_BINARY=$<TARGET_FILE:tompouce>")
    add_test(NAME collab_lan_tmux_qa_script COMMAND "${Python3_EXECUTABLE}"
        tests/test_collab_lan_tmux_qa.py)
    set_tests_properties(collab_lan_tmux_qa_script PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 30)
    if(TARGET tompouce-director)
        tompouce_test(collab_lan_join)
        target_link_libraries(test_collab_lan_join PRIVATE
            PkgConfig::LIBSODIUM_COLLAB)
        add_dependencies(test_collab_lan_join tompouce-director)
        target_compile_definitions(test_collab_lan_join PRIVATE
            "TOMPOUCE_DIRECTOR_BIN=\"$<TARGET_FILE:tompouce-director>\"")
        set_tests_properties(collab_lan_join PROPERTIES
            RUN_SERIAL TRUE TIMEOUT 60)
        tompouce_test(collab_local_director)
        add_dependencies(test_collab_local_director tompouce-director)
        set_tests_properties(collab_local_director PROPERTIES
            RUN_SERIAL TRUE TIMEOUT 30)
    endif()
    # Network smoke test against a running director; skips unless
    # TOMPOUCE_LIVE_URL or --url is set. See docs/hosting.md §8.1.
    tompouce_test(collab_live)
    target_link_libraries(test_collab_live PRIVATE PkgConfig::LIBSODIUM_COLLAB)
    set_tests_properties(collab_live PROPERTIES LABELS "live" TIMEOUT 300)
    tompouce_test(collab_latency)
    tompouce_test(collab_link)
    if(WITH_DIRECTOR)
        tompouce_test(director_codes)
        tompouce_test(director_api)
        tompouce_test(director_lobby)
        target_include_directories(test_director_lobby PRIVATE director include)
        target_link_libraries(test_director_lobby PRIVATE PkgConfig::LIBSODIUM_COLLAB)
        tompouce_test(director_health)
        add_dependencies(test_director_health embedded_web_assets)
        target_link_libraries(test_director_health PRIVATE
            PkgConfig::LIBWEBSOCKETS)
        tompouce_test(director_log)
        target_include_directories(test_director_log PRIVATE director)
        tompouce_test(director_config)
        target_include_directories(test_director_config PRIVATE director)
        target_include_directories(test_director_codes PRIVATE director)
        target_compile_definitions(test_director_codes PRIVATE
            DIRECTOR_CODES_STANDALONE)
        target_include_directories(test_director_api PRIVATE director)
        target_sources(test_director_api PRIVATE director/client_limit.c
            director/config.c director/creation_token.c director/log.c)
        target_link_libraries(test_director_codes PRIVATE
            PkgConfig::LIBWEBSOCKETS PkgConfig::LIBSODIUM_COLLAB)
        target_link_libraries(test_director_api PRIVATE
            PkgConfig::LIBWEBSOCKETS PkgConfig::LIBSODIUM_COLLAB)
    endif()
    tompouce_test(blob_store)
    target_include_directories(test_blob_store PRIVATE director)
    target_compile_definitions(test_collab_link PRIVATE
        "TOMPOUCE_BIN=\"$<TARGET_FILE:tompouce>\"")
    add_dependencies(test_collab_link tompouce)
    set_tests_properties(collab_flow PROPERTIES TIMEOUT 600 RESOURCE_LOCK "collab-config")
    set_tests_properties(collab_room PROPERTIES RESOURCE_LOCK "collab-config")
    set_tests_properties(collab_link PROPERTIES TIMEOUT 120)
    add_test(NAME collab_link_tui COMMAND "${Python3_EXECUTABLE}"
        tests/test_collab_link_tui.py)
    set_tests_properties(collab_link_tui PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 60
        ENVIRONMENT "TOMPOUCE_TEST_BINARY=$<TARGET_FILE:tompouce>")
    add_test(NAME join_code_tui COMMAND "${Python3_EXECUTABLE}"
        tests/test_join_code_tui.py)
    set_tests_properties(join_code_tui PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120
        ENVIRONMENT "TOMPOUCE_TEST_BINARY=$<TARGET_FILE:tompouce>"
        RUN_SERIAL TRUE)
    add_test(NAME jam_session_tui COMMAND "${Python3_EXECUTABLE}"
        tests/test_jam_session_tui.py)
    set_tests_properties(jam_session_tui PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 180
        ENVIRONMENT "TOMPOUCE_TEST_BINARY=$<TARGET_FILE:tompouce>"
        RUN_SERIAL TRUE)
    add_test(NAME scan_picker_tui COMMAND "${Python3_EXECUTABLE}"
        tests/test_scan_picker_tui.py)
    set_tests_properties(scan_picker_tui PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120
        ENVIRONMENT "TOMPOUCE_TEST_BINARY=$<TARGET_FILE:tompouce>"
        RUN_SERIAL TRUE)
    # Userspace impairment proxy self-test (§17.3 approach A): echo server
    # plus subprocess proxy, stdlib only. The flow suite drives Alice and
    # Bob through it when TOMPOUCE_NETEM is set (see scripts/netem-matrix.sh).
    add_test(NAME netem_proxy COMMAND "${Python3_EXECUTABLE}"
        tests/test_netem_proxy.py)
    set_tests_properties(netem_proxy PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120)
    target_link_libraries(test_collab_crypto PRIVATE PkgConfig::LIBSODIUM_COLLAB)
    target_link_libraries(test_collab_samples PRIVATE PkgConfig::LIBSODIUM_COLLAB)
    target_link_libraries(test_collab_flow PRIVATE PkgConfig::LIBSODIUM_COLLAB)
    target_link_libraries(test_collab_room PRIVATE PkgConfig::LIBSODIUM_COLLAB)
    # Impaired-path matrix: scripted clients and the real client route
    # through netem_proxy.py when TOMPOUCE_NETEM is set.
    target_compile_definitions(test_collab_flow PRIVATE
        "TOMPOUCE_PYTHON_BIN=\"${Python3_EXECUTABLE}\""
        "TOMPOUCE_NETEM_PROXY=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/netem_proxy.py\"")
    if(TARGET tompouce-director)
        add_dependencies(test_collab_transport tompouce-director)
        target_compile_definitions(test_collab_transport PRIVATE "TOMPOUCE_DIRECTOR_BIN=\"$<TARGET_FILE:tompouce-director>\"")
    endif()
else()
    message(STATUS "collab_transport: skipped, WITH_COLLAB off")
endif()
# Director operator surface: permission-gated Unix socket, census and
# unban protocol, plus the installed client (no TLS fixture needed).
if(WITH_COLLAB AND TARGET tompouce-director)
    tompouce_test(director_admin)
    target_include_directories(test_director_admin PRIVATE director include)
    target_sources(test_director_admin PRIVATE director/log.c
        director/node.c src/collab_lan.c)
    target_link_libraries(test_director_admin PRIVATE PkgConfig::LIBWEBSOCKETS PkgConfig::LIBSODIUM_COLLAB PkgConfig::LIBCJSON)
    add_dependencies(test_director_admin tompouce-director tompouce-directorctl)
    target_compile_definitions(test_director_admin PRIVATE
        "TOMPOUCE_DIRECTOR_BIN=\"$<TARGET_FILE:tompouce-director>\""
        "TOMPOUCE_DIRECTORCTL_BIN=\"$<TARGET_FILE:tompouce-directorctl>\"")
    set_tests_properties(director_admin PROPERTIES TIMEOUT 120)
    tompouce_test(director_quota)
    target_include_directories(test_director_quota PRIVATE director include)
    target_link_libraries(test_director_quota PRIVATE PkgConfig::LIBWEBSOCKETS PkgConfig::LIBSODIUM_COLLAB PkgConfig::LIBCJSON m)
    add_dependencies(test_director_quota tompouce-director)
    target_compile_definitions(test_director_quota PRIVATE "TOMPOUCE_DIRECTOR_BIN=\"$<TARGET_FILE:tompouce-director>\"")
    set_tests_properties(director_quota PROPERTIES TIMEOUT 120)
    tompouce_test(creation_token)
    target_link_libraries(test_creation_token PRIVATE PkgConfig::LIBSODIUM_COLLAB)
    tompouce_test(director_ban_prefix)
    target_include_directories(test_director_ban_prefix PRIVATE director include)
    target_link_libraries(test_director_ban_prefix PRIVATE PkgConfig::LIBWEBSOCKETS PkgConfig::LIBSODIUM_COLLAB PkgConfig::LIBCJSON m)
    add_executable(test_director_load tests/test_director_load.c
        director/load.c director/room.c director/rate_limits.c
        director/blob_store.c director/store.c director/log.c
        src/collab_proto.c src/collab_crypto.c)
    set_target_properties(test_director_load PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_director_load PRIVATE -UNDEBUG)
    target_include_directories(test_director_load PRIVATE director include)
    target_link_libraries(test_director_load PRIVATE
        PkgConfig::LIBWEBSOCKETS PkgConfig::LIBSODIUM_COLLAB
        PkgConfig::LIBCJSON m)
    add_test(NAME director_load COMMAND test_director_load)
    set_tests_properties(director_load PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120)
    add_executable(test_director_fuzz tests/test_director_fuzz.c
        director/load.c director/room.c director/rate_limits.c
        director/blob_store.c director/store.c director/codes.c
        director/client_limit.c
        src/collab_proto.c src/collab_crypto.c)
    set_target_properties(test_director_fuzz PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_director_fuzz PRIVATE -UNDEBUG)
    target_include_directories(test_director_fuzz PRIVATE director include)
    target_link_libraries(test_director_fuzz PRIVATE
        PkgConfig::LIBWEBSOCKETS PkgConfig::LIBSODIUM_COLLAB
        PkgConfig::LIBCJSON m)
    add_test(NAME director_fuzz COMMAND test_director_fuzz)
    set_tests_properties(director_fuzz PROPERTIES
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120)
    # §13.7 review: parse/dispatch the same frame harness under ASan/UBSan.
    # Kept out of the default suite because sanitizer builds are slower; run
    # with `cmake --build build --target test-director-fuzz-sanitize`.
    add_executable(test_director_fuzz_sanitize EXCLUDE_FROM_ALL
        tests/test_director_fuzz.c
        director/load.c director/room.c director/rate_limits.c
        director/blob_store.c director/store.c director/codes.c
        director/client_limit.c
        src/collab_proto.c src/collab_crypto.c)
    set_target_properties(test_director_fuzz_sanitize PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_director_fuzz_sanitize PRIVATE
        -UNDEBUG -O1 -g -fsanitize=address,undefined
        -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    target_link_options(test_director_fuzz_sanitize PRIVATE
        -fsanitize=address,undefined)
    target_include_directories(test_director_fuzz_sanitize PRIVATE
        director include)
    target_link_libraries(test_director_fuzz_sanitize PRIVATE
        PkgConfig::LIBWEBSOCKETS PkgConfig::LIBSODIUM_COLLAB
        PkgConfig::LIBCJSON m)
    add_custom_target(test-director-fuzz-sanitize
        COMMAND "${CMAKE_COMMAND}" -E env
            "ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:quarantine_size_mb=1"
            "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
            $<TARGET_FILE:test_director_fuzz_sanitize>
        DEPENDS test_director_fuzz_sanitize
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
endif()
# Lobby nick exchange: two concurrent bare-link clients must see each
# other's nicks (needs openssl for the throwaway TLS fixture).
if(WITH_COLLAB AND TARGET tompouce-director)
    find_program(TOMPOUCE_OPENSSL_EXECUTABLE NAMES openssl)
    if(TOMPOUCE_OPENSSL_EXECUTABLE)
        tompouce_test(director_lobby_nicks)
        target_include_directories(test_director_lobby_nicks PRIVATE director include)
        target_link_libraries(test_director_lobby_nicks PRIVATE PkgConfig::LIBWEBSOCKETS PkgConfig::LIBSODIUM_COLLAB)
        add_dependencies(test_director_lobby_nicks tompouce-director)
        target_compile_definitions(test_director_lobby_nicks PRIVATE
            "TOMPOUCE_OPENSSL_BIN=\"${TOMPOUCE_OPENSSL_EXECUTABLE}\""
            "TOMPOUCE_DIRECTOR_BIN=\"$<TARGET_FILE:tompouce-director>\"")
        set_tests_properties(director_lobby_nicks PROPERTIES TIMEOUT 120)
    else()
        message(STATUS "director_lobby_nicks: skipped, openssl CLI not found")
    endif()
endif()
# Real TLS chain/hostname/mTLS coverage. The openssl CLI only creates an
# isolated fixture; the director and client still use their normal TLS stacks.
if(WITH_COLLAB AND TARGET tompouce-director)
    find_program(TOMPOUCE_OPENSSL_EXECUTABLE NAMES openssl)
    if(TOMPOUCE_OPENSSL_EXECUTABLE)
        tompouce_test(director_tls)
        target_compile_definitions(test_director_tls PRIVATE
            "TOMPOUCE_OPENSSL_BIN=\"${TOMPOUCE_OPENSSL_EXECUTABLE}\"")
        add_dependencies(test_director_tls tompouce-director)
        set_tests_properties(director_tls PROPERTIES TIMEOUT 120)
    else()
        message(STATUS "director_tls: skipped, openssl CLI not found")
    endif()
endif()
target_link_libraries(test_websamp_security PRIVATE ${CMAKE_DL_LIBS})
target_link_options(test_websamp_security PRIVATE -Wl,--export-dynamic)
set_tests_properties(carla_host PROPERTIES
    ENVIRONMENT "TOMPOUCE_CARLA_TEST_HOST=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/carla-managed-sleep.sh")

if(LILV_FOUND)
    set(LV2_TEST_FIXTURE "${CMAKE_CURRENT_BINARY_DIR}/tests/lv2-fixture")
    set(LV2_TEST_BUNDLE "${LV2_TEST_FIXTURE}/tompouce-test.lv2")
    set(LV2_TEST_STATE "${CMAKE_CURRENT_BINARY_DIR}/tests/lv2-state")
    file(MAKE_DIRECTORY "${LV2_TEST_BUNDLE}")
    file(MAKE_DIRECTORY "${LV2_TEST_STATE}")
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/lv2-test/manifest.ttl"
        "${LV2_TEST_BUNDLE}/manifest.ttl" COPYONLY)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/lv2-test/gain.ttl"
        "${LV2_TEST_BUNDLE}/gain.ttl" COPYONLY)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/lv2-test/midi-synth.ttl"
        "${LV2_TEST_BUNDLE}/midi-synth.ttl" COPYONLY)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/lv2-test/midi-preset.ttl"
        "${LV2_TEST_BUNDLE}/midi-preset.ttl" COPYONLY)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/lv2-test/midi-state.ttl"
        "${LV2_TEST_STATE}/midi-state.ttl" COPYONLY)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/lv2-test/midi-state-loud.ttl"
        "${LV2_TEST_STATE}/midi-state-loud.ttl" COPYONLY)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/lv2-test/midi-state-property.ttl"
        "${LV2_TEST_STATE}/midi-state-property.ttl" COPYONLY)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/lv2-test/midi-state-wrong.ttl"
        "${LV2_TEST_STATE}/midi-state-wrong.ttl" COPYONLY)
    add_library(tompouce_lv2_test_gain MODULE tests/fixtures/lv2-test/gain.c)
    set_target_properties(tompouce_lv2_test_gain PROPERTIES
        PREFIX "" OUTPUT_NAME "gain" LIBRARY_OUTPUT_DIRECTORY "${LV2_TEST_BUNDLE}")
    add_library(tompouce_lv2_test_midi MODULE tests/fixtures/lv2-test/midi-synth.c)
    set_target_properties(tompouce_lv2_test_midi PROPERTIES
        PREFIX "" OUTPUT_NAME "midi-synth" LIBRARY_OUTPUT_DIRECTORY "${LV2_TEST_BUNDLE}")
    add_dependencies(test_lv2_worker tompouce_lv2_test_gain tompouce_lv2_test_midi)
    add_test(NAME lv2_worker_fixture COMMAND test_lv2_worker)
    set_tests_properties(lv2_worker_fixture PROPERTIES
        ENVIRONMENT "LV2_PATH=${LV2_TEST_FIXTURE};TOMPOUCE_LV2_TEST_PLUGIN=urn:tompouce:test:gain;TOMPOUCE_LV2_STATE=${LV2_TEST_STATE}"
        TIMEOUT 120)
    set_tests_properties(live_lv2 PROPERTIES
        ENVIRONMENT "LV2_PATH=${LV2_TEST_FIXTURE};TOMPOUCE_LV2_STATE=${LV2_TEST_STATE}" TIMEOUT 120)
    add_dependencies(test_live_lv2 tompouce_lv2_test_midi)
endif()

# Instrument both preparation implementations (included by the fixture),
# the lock profiler and SIMD initialization when checking their concurrency.
add_executable(test_convolution_prepare_tsan EXCLUDE_FROM_ALL
    tests/test_convolution_prepare.c src/prep_profile.c src/convolution_mix.c)
set_target_properties(test_convolution_prepare_tsan PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
target_compile_options(test_convolution_prepare_tsan PRIVATE -UNDEBUG -g -fsanitize=thread -fno-omit-frame-pointer)
target_link_options(test_convolution_prepare_tsan PRIVATE -fsanitize=thread)
target_link_libraries(test_convolution_prepare_tsan PRIVATE tompouce_core)
add_custom_target(test-convolution-prepare-tsan
    COMMAND $<TARGET_FILE:test_convolution_prepare_tsan>
    DEPENDS test_convolution_prepare_tsan WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

foreach(variant simd simd_portable simd_sanitize)
    add_executable(test_convolution_${variant} EXCLUDE_FROM_ALL tests/test_convolution_simd.c)
    target_compile_options(test_convolution_${variant} PRIVATE -UNDEBUG -O3 -ffp-contract=off -funroll-loops)
    target_link_libraries(test_convolution_${variant} PRIVATE tompouce_core)
    set_target_properties(test_convolution_${variant} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
endforeach()
set_target_properties(test_convolution_simd test_convolution_simd_portable PROPERTIES EXCLUDE_FROM_ALL FALSE)
target_compile_definitions(test_convolution_simd_portable PRIVATE TOMPOUCE_DISABLE_SIMD)
target_compile_options(test_convolution_simd_sanitize PRIVATE -g -fsanitize=address,undefined -fno-omit-frame-pointer)
target_link_options(test_convolution_simd_sanitize PRIVATE -fsanitize=address,undefined)
foreach(mode auto c sse2 avx avx2 invalid)
    add_test(NAME convolution_${mode} COMMAND test_convolution_simd)
    set_tests_properties(convolution_${mode} PROPERTIES ENVIRONMENT "TOMPOUCE_SIMD=${mode}" TIMEOUT 120)
endforeach()
add_test(NAME convolution_portable COMMAND test_convolution_simd_portable)
set_tests_properties(convolution_portable PROPERTIES ENVIRONMENT "TOMPOUCE_SIMD=avx2" TIMEOUT 120)
add_executable(test_dsp_supersaw_simd EXCLUDE_FROM_ALL tests/test_dsp_supersaw_simd.c)
set_target_properties(test_dsp_supersaw_simd PROPERTIES EXCLUDE_FROM_ALL FALSE
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
target_compile_options(test_dsp_supersaw_simd PRIVATE -UNDEBUG -O3 -ffp-contract=off -funroll-loops)
target_link_libraries(test_dsp_supersaw_simd PRIVATE tompouce_core)
add_test(NAME dsp_supersaw_simd COMMAND test_dsp_supersaw_simd)
set_tests_properties(dsp_supersaw_simd PROPERTIES ENVIRONMENT "TOMPOUCE_SIMD=auto" TIMEOUT 60)

add_executable(test_render_block EXCLUDE_FROM_ALL tests/test_render_block.c)
set_target_properties(test_render_block PROPERTIES EXCLUDE_FROM_ALL FALSE
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
target_compile_options(test_render_block PRIVATE -UNDEBUG -O3 -ffp-contract=off -funroll-loops)
target_link_libraries(test_render_block PRIVATE tompouce_core)
add_test(NAME render_block COMMAND test_render_block)
set_tests_properties(render_block PROPERTIES ENVIRONMENT "TOMPOUCE_SIMD=auto" TIMEOUT 60)

add_executable(test_vocoder_tails_simd EXCLUDE_FROM_ALL tests/test_vocoder_tails_simd.c)
set_target_properties(test_vocoder_tails_simd PROPERTIES EXCLUDE_FROM_ALL FALSE
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
target_compile_options(test_vocoder_tails_simd PRIVATE -UNDEBUG -O3 -ffp-contract=off -funroll-loops)
target_link_libraries(test_vocoder_tails_simd PRIVATE tompouce_core)
add_test(NAME vocoder_tails_simd COMMAND test_vocoder_tails_simd)
set_tests_properties(vocoder_tails_simd PROPERTIES ENVIRONMENT "TOMPOUCE_SIMD=auto" TIMEOUT 60)

add_executable(test_voice_soa_dsp EXCLUDE_FROM_ALL tests/test_voice_soa_dsp.c)
set_target_properties(test_voice_soa_dsp PROPERTIES EXCLUDE_FROM_ALL FALSE
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
target_compile_options(test_voice_soa_dsp PRIVATE -UNDEBUG -O3 -ffp-contract=off -funroll-loops)
target_link_libraries(test_voice_soa_dsp PRIVATE tompouce_core)
add_test(NAME voice_soa_dsp COMMAND test_voice_soa_dsp)
set_tests_properties(voice_soa_dsp PROPERTIES ENVIRONMENT "TOMPOUCE_SIMD=auto" TIMEOUT 60)

add_executable(test_soa_voice EXCLUDE_FROM_ALL tests/test_soa_voice.c)
set_target_properties(test_soa_voice PROPERTIES EXCLUDE_FROM_ALL FALSE
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
target_compile_options(test_soa_voice PRIVATE -UNDEBUG -O3 -ffp-contract=off -funroll-loops)
target_link_libraries(test_soa_voice PRIVATE tompouce_core)
add_test(NAME soa_voice COMMAND test_soa_voice)
set_tests_properties(soa_voice PROPERTIES ENVIRONMENT "TOMPOUCE_SIMD=auto" TIMEOUT 60)

add_custom_target(test-simd-sanitize
    COMMAND "${CMAKE_COMMAND}" -E env TOMPOUCE_SIMD=c $<TARGET_FILE:test_convolution_simd_sanitize>
    COMMAND "${CMAKE_COMMAND}" -E env TOMPOUCE_SIMD=sse2 $<TARGET_FILE:test_convolution_simd_sanitize>
    COMMAND "${CMAKE_COMMAND}" -E env TOMPOUCE_SIMD=avx $<TARGET_FILE:test_convolution_simd_sanitize>
    COMMAND "${CMAKE_COMMAND}" -E env TOMPOUCE_SIMD=avx2 $<TARGET_FILE:test_convolution_simd_sanitize>
    DEPENDS test_convolution_simd_sanitize WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

set(test_environment "TOMPOUCE_TEST_BINARY=$<TARGET_FILE:tompouce>")
foreach(name terminal_render_pty install sound_import sounds companion daemon osc tui_pty)
    add_test(NAME ${name} COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_${name}.py")
    set_tests_properties(${name} PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        ENVIRONMENT "${test_environment};TOMPOUCE_RENDER_TEST_BINARY=$<TARGET_FILE:test_terminal_render>" TIMEOUT 300)
endforeach()
set_tests_properties(tui_pty PROPERTIES LABELS "ui" RUN_SERIAL TRUE)
set_tests_properties(terminal_render_pty PROPERTIES LABELS "ui")
add_test(NAME managed_carla COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_managed_carla.py")
set_tests_properties(managed_carla PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    ENVIRONMENT "${test_environment}" TIMEOUT 240 RUN_SERIAL TRUE)
add_test(NAME lv2_browser_pty COMMAND "${CMAKE_COMMAND}" -E env
    "TOMPOUCE_TEST_FILTER=LV2 plugin category"
    "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tui_pty.py")
set_tests_properties(lv2_browser_pty PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    ENVIRONMENT "${test_environment}" TIMEOUT 120 RUN_SERIAL TRUE)
add_test(NAME live_controls_reference COMMAND node js/test-live-controls.mjs)
add_test(NAME hydra_webgl COMMAND node scripts/hydra-webgl-qa.mjs)
set_tests_properties(hydra_webgl PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120 RUN_SERIAL TRUE)
add_test(NAME text_encoding COMMAND node js/test-text-encoding.mjs)
set_tests_properties(text_encoding PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 30)
add_test(NAME collab_link_vectors COMMAND node js/test-collab-link-vectors.mjs)
set_tests_properties(collab_link_vectors PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 30)
add_test(NAME collab_flok_vectors COMMAND node js/test-collab-flok.mjs)
set_tests_properties(collab_flok_vectors PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 30)
add_test(NAME collab_acceptance COMMAND node scripts/collab-acceptance-qa.mjs)
set_tests_properties(collab_acceptance PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120)
if(TARGET tompouce-director)
    set_tests_properties(collab_acceptance PROPERTIES
        ENVIRONMENT "TOMPOUCE_DIRECTOR_BIN=$<TARGET_FILE:tompouce-director>")
endif()
add_test(NAME web_collab COMMAND node scripts/web-collab-qa.mjs /tmp/tompouce-web-collab-qa)
set_tests_properties(web_collab PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 120)
add_test(NAME qr_render COMMAND node scripts/qr-render-qa.mjs)
set_tests_properties(qr_render PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 60)
set_tests_properties(live_controls_reference PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" TIMEOUT 30
    ENVIRONMENT "TOMPOUCE_LIVE_CONTROLS_BINARY=$<TARGET_FILE:test_live_sliders>")
add_custom_target(test-controls-reference-web
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_LIVE_CONTROLS_BINARY=$<TARGET_FILE:test_live_sliders>"
        node js/test-live-controls.mjs
    COMMAND node scripts/controls-reference-qa.mjs
    DEPENDS test_live_sliders WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_custom_target(test-csound-reference-web
    COMMAND $<TARGET_FILE:test_csound>
    COMMAND node scripts/csound-reference-qa.mjs
    DEPENDS test_csound WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_custom_target(test-prebake-reference-web
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_PREBAKE_BINARY=$<TARGET_FILE:test_javascript>"
        node scripts/prebake-reference-qa.mjs
    DEPENDS test_javascript
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)

add_custom_target(test-voice-reference-web
    COMMAND node scripts/voice-pool-reference-qa.mjs
    COMMAND node scripts/voice-eviction-reference-qa.mjs
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_VOICE_BINARY=$<TARGET_FILE:test_audio_performance>"
        node scripts/voice-edge-reference-qa.mjs
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_VOICE_BINARY=$<TARGET_FILE:test_audio_performance>"
        node scripts/voice-vowel-reference-qa.mjs
    DEPENDS test_audio_performance WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_custom_target(test-duck-reference-web
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_LIVE_CONTROLS_BINARY=$<TARGET_FILE:test_live_sliders>"
        node scripts/duck-preparation-reference-qa.mjs
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_LIVE_CONTROLS_BINARY=$<TARGET_FILE:test_live_sliders>"
        node scripts/duck-timing-reference-qa.mjs
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_LIVE_CONTROLS_BINARY=$<TARGET_FILE:test_live_sliders>"
        node scripts/duck-timer-reference-qa.mjs
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_LIVE_CONTROLS_BINARY=$<TARGET_FILE:test_live_sliders>"
        node scripts/duck-mapping-reference-qa.mjs
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_DUCK_ONSET_BINARY=$<TARGET_FILE:test_duck_onset>"
        node scripts/duck-onset-reference-qa.mjs
    DEPENDS test_live_sliders test_duck_onset WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

# Diagnostic only: compile-stage Bakery query medians. Not a 200 ms gate.
add_custom_target(profile-bakery-query
    COMMAND node scripts/profile-pattern-query.mjs "$<TARGET_FILE:test_javascript>"
    DEPENDS test_javascript WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_custom_target(profile-prep-deadlines
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_PREP_DEADLINE_BINARY=$<TARGET_FILE:test_prep_deadlines>"
        node scripts/prep-deadline-qa.mjs
    DEPENDS test_prep_deadlines WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_custom_target(profile-prep-backend
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_PREP_DEADLINE_BINARY=$<TARGET_FILE:test_prep_deadlines>"
        "TOMPOUCE_AUDIO_PROBE=$<TARGET_FILE:probe_audio_output>"
        node scripts/prep-backend-qa.mjs
    DEPENDS test_prep_deadlines probe_audio_output WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_custom_target(profile-long-room-backend
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_PREP_DEADLINE_BINARY=$<TARGET_FILE:test_prep_deadlines>"
        "TOMPOUCE_AUDIO_PROBE=$<TARGET_FILE:probe_audio_output>"
        node scripts/prep-backend-qa.mjs /tmp/tompouce-long-room-backend --long-rooms
    DEPENDS test_prep_deadlines probe_audio_output WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_custom_target(test-midi-reference-web
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_MIDI_BINARY=$<TARGET_FILE:test_midi>"
        node scripts/midi-reference-qa.mjs
    DEPENDS test_midi WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_custom_target(test-midi-input-reference-web
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_MIDI_INPUT_BINARY=$<TARGET_FILE:test_midi>"
        node scripts/midi-input-reference-qa.mjs
    DEPENDS test_midi WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_custom_target(test-live-reference-web
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_LIVE_ONSET_BINARY=$<TARGET_FILE:test_live_sliders>"
        node scripts/live-change-reference-qa.mjs
    DEPENDS test_live_sliders WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)

add_executable(bench_simd EXCLUDE_FROM_ALL tests/bench_simd.c)
target_compile_options(bench_simd PRIVATE -UNDEBUG)
target_link_libraries(bench_simd PRIVATE tompouce_core)
set_target_properties(bench_simd PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    # Only benchmark translation units change; linked DSP/dependencies stay at
    # the normal build settings. Never enable these flags on the main engine.
    foreach(variant o3 profile)
        add_executable(bench_simd_${variant} EXCLUDE_FROM_ALL tests/bench_simd.c)
        target_compile_options(bench_simd_${variant} PRIVATE -UNDEBUG)
        target_link_libraries(bench_simd_${variant} PRIVATE tompouce_core)
        set_target_properties(bench_simd_${variant} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    endforeach()
    target_compile_options(bench_simd_o3 PRIVATE -O3 -ffp-contract=off)
    target_compile_options(bench_simd_profile PRIVATE -O2 -pg -fno-inline -fno-ipa-cp -fno-ipa-sra)
    target_link_options(bench_simd_profile PRIVATE -pg)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        add_executable(bench_simd_avx2 EXCLUDE_FROM_ALL tests/bench_simd.c)
        target_compile_options(bench_simd_avx2 PRIVATE -UNDEBUG -O3 -mavx2 -ffp-contract=off)
        target_link_libraries(bench_simd_avx2 PRIVATE tompouce_core)
        set_target_properties(bench_simd_avx2 PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    endif()
endif()

add_executable(render_audio EXCLUDE_FROM_ALL tests/render_audio.c)
add_executable(render_convolution EXCLUDE_FROM_ALL tests/render_convolution.c)
add_executable(render_supersaw EXCLUDE_FROM_ALL tests/render_supersaw.c)
target_link_libraries(render_supersaw PRIVATE tompouce_core)
set_target_properties(render_supersaw PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
target_compile_options(render_supersaw PRIVATE -UNDEBUG)
add_custom_target(test-supersaw-reference-web
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_RENDER_SUPERSAW=$<TARGET_FILE:render_supersaw>"
        node scripts/supersaw-reference-qa.mjs
    DEPENDS render_supersaw WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)
target_link_libraries(render_convolution PRIVATE tompouce_core)
set_target_properties(render_convolution PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
add_custom_target(test-room-reference-web
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_RENDER_CONVOLUTION=$<TARGET_FILE:render_convolution>"
        node scripts/room-reference-qa.mjs
    DEPENDS render_convolution WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    USES_TERMINAL VERBATIM)
set_target_properties(render_audio PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
target_compile_options(render_audio PRIVATE -UNDEBUG)
target_link_libraries(render_audio PRIVATE tompouce_core)
add_custom_target(compare-audio
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_RENDER_AUDIO=$<TARGET_FILE:render_audio>"
        node scripts/compare-audio.mjs
    DEPENDS render_audio WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)
add_custom_target(test-wtphaserand-randomness
    COMMAND "${CMAKE_COMMAND}" -E env "TOMPOUCE_RENDER_AUDIO=$<TARGET_FILE:render_audio>"
        node scripts/wtphaserand-randomness-qa.mjs
    DEPENDS render_audio WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)
add_custom_target(test-examples COMMAND $<TARGET_FILE:test_examples> DEPENDS test_examples
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL)
add_custom_target(test-tui
    COMMAND "${CMAKE_COMMAND}" -E env "${test_environment}"
        "${Python3_EXECUTABLE}" tests/test_tui_pty.py
    DEPENDS tompouce WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)

# These tests include audio_output.c with stubs, or deliberately disable native
# servers. Keep the PortAudio probe's feature flags separate from the core.
add_executable(bench_collab_compile EXCLUDE_FROM_ALL
    tests/bench_collab_compile.c)
set_target_properties(bench_collab_compile PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
target_link_libraries(bench_collab_compile PRIVATE tompouce_core)
add_custom_target(bench-collab-compile
    COMMAND $<TARGET_FILE:bench_collab_compile>
    DEPENDS bench_collab_compile
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)

add_executable(probe_audio_output EXCLUDE_FROM_ALL tests/probe_audio_output.c)
target_link_libraries(probe_audio_output PRIVATE tompouce_core)
add_executable(probe_audio_portaudio EXCLUDE_FROM_ALL tests/probe_audio_output.c src/audio_output.c)
target_compile_options(probe_audio_portaudio PRIVATE -UHAVE_PIPEWIRE -UHAVE_PULSE)
target_link_libraries(probe_audio_portaudio PRIVATE tompouce_core)
foreach(name probe_audio_output probe_audio_portaudio)
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
endforeach()
add_custom_target(test-audio-backends
    COMMAND $<TARGET_FILE:test_audio_output>
    COMMAND "${CMAKE_COMMAND}" -E env "${test_environment}"
        "TOMPOUCE_AUDIO_PROBE=$<TARGET_FILE:probe_audio_output>"
        "TOMPOUCE_PORTAUDIO_PROBE=$<TARGET_FILE:probe_audio_portaudio>"
        "${Python3_EXECUTABLE}" tests/test_audio_backends.py
    DEPENDS tompouce test_audio_output probe_audio_output probe_audio_portaudio
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)

foreach(name audio audio_performance stretch convolution_prepare room duck_onset native_synth dsp editor terminal_render live_sliders csound midi gm_webaudiofont websamp js_worker mcp_security websamp_security javascript lv2 lv2_worker live_lv2 carla_host scheduler_collab)
    set(sources tests/test_${name}.c)
    if(NOT name STREQUAL "editor" AND NOT name STREQUAL "terminal_render" AND NOT name STREQUAL "csound"
        AND NOT name STREQUAL "mcp_security" AND NOT name STREQUAL "websamp_security" AND NOT name STREQUAL "stretch"
        AND NOT name STREQUAL "convolution_prepare")
        list(APPEND sources src/stretch.c)
    endif()
    if(name STREQUAL "native_synth")
        list(APPEND sources src/native_synth.c src/gm_synth.c)
    endif()
    if(name STREQUAL "room")
        list(APPEND sources src/convolution.c src/convolution_mix.c src/reverb_impulse.c)
    endif()
    if(name STREQUAL "dsp")
        list(APPEND sources src/dsp.c src/periodic.c)
    endif()
    if(name STREQUAL "websamp")
        list(APPEND sources src/sampler.c)
    endif()
    if(name STREQUAL "javascript")
        list(APPEND sources src/javascript.c src/prebake_store.c src/slider.c src/rational.c)
    endif()
    if(name STREQUAL "csound")
        list(APPEND sources src/javascript.c src/prebake_store.c)
    endif()
    if(name STREQUAL "live_sliders")
        list(APPEND sources src/slider.c src/javascript.c src/prebake_store.c src/js_audio.c src/duck_onset.c)
    endif()
    if(name STREQUAL "midi")
        list(APPEND sources src/midi.c src/slider.c src/javascript.c src/prebake_store.c src/js_audio.c src/duck_onset.c)
    endif()
    if(name STREQUAL "lv2")
        list(APPEND sources src/lv2_host.c)
    endif()
    if(name STREQUAL "lv2_worker")
        list(APPEND sources src/lv2_host.c src/lv2_worker.c)
    endif()
    if(name STREQUAL "live_lv2")
        list(APPEND sources src/live_lv2.c src/lv2_worker.c)
    endif()
    add_executable(test_${name}_sanitize EXCLUDE_FROM_ALL ${sources})
    set_target_properties(test_${name}_sanitize PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_${name}_sanitize PRIVATE -UNDEBUG -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_${name}_sanitize PRIVATE -fsanitize=address,undefined)
    target_link_libraries(test_${name}_sanitize PRIVATE tompouce_core)
    if(name STREQUAL "live_sliders")
        target_compile_definitions(test_live_sliders_sanitize PRIVATE
            TOMPOUCE_TEST_CSOUND_WORKER="$<TARGET_FILE:test_live_sliders>")
        add_dependencies(test_live_sliders_sanitize test_live_sliders)
    endif()
    if(name STREQUAL "csound")
        target_compile_definitions(test_csound_sanitize PRIVATE
            TOMPOUCE_TEST_CSOUND_WORKER="$<TARGET_FILE:test_csound>")
        add_dependencies(test_csound_sanitize test_csound)
    endif()
    if(name STREQUAL "midi")
        target_compile_definitions(test_midi_sanitize PRIVATE
            TOMPOUCE_TEST_CSOUND_WORKER="$<TARGET_FILE:test_midi>")
        add_dependencies(test_midi_sanitize test_midi)
    endif()
endforeach()
if(WITH_COLLAB)
    add_executable(test_collab_transport_sanitize EXCLUDE_FROM_ALL tests/test_collab_transport.c)
    set_target_properties(test_collab_transport_sanitize PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_collab_transport_sanitize PRIVATE -UNDEBUG -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_collab_transport_sanitize PRIVATE -fsanitize=address,undefined)
    target_link_libraries(test_collab_transport_sanitize PRIVATE tompouce_core)
    add_executable(test_collab_cap_sanitize EXCLUDE_FROM_ALL tests/test_collab_cap.c)
    set_target_properties(test_collab_cap_sanitize PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_collab_cap_sanitize PRIVATE -UNDEBUG -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_collab_cap_sanitize PRIVATE -fsanitize=address,undefined)
    target_link_libraries(test_collab_cap_sanitize PRIVATE tompouce_core)
    add_executable(test_collab_link_sanitize EXCLUDE_FROM_ALL tests/test_collab_link.c)
    set_target_properties(test_collab_link_sanitize PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_collab_link_sanitize PRIVATE -UNDEBUG -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_collab_link_sanitize PRIVATE -fsanitize=address,undefined)
    target_link_libraries(test_collab_link_sanitize PRIVATE tompouce_core)
    target_compile_definitions(test_collab_link_sanitize PRIVATE
        "TOMPOUCE_BIN=\"$<TARGET_FILE:tompouce>\"")
    add_dependencies(test_collab_link_sanitize tompouce)
    add_executable(test_collab_crypto_sanitize EXCLUDE_FROM_ALL tests/test_collab_crypto.c)
    set_target_properties(test_collab_crypto_sanitize PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_compile_options(test_collab_crypto_sanitize PRIVATE -UNDEBUG -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(test_collab_crypto_sanitize PRIVATE -fsanitize=address,undefined)
    target_link_libraries(test_collab_crypto_sanitize PRIVATE tompouce_core)
endif()
target_link_libraries(test_websamp_security_sanitize PRIVATE ${CMAKE_DL_LIBS})
target_link_options(test_websamp_security_sanitize PRIVATE -Wl,--export-dynamic)
set(collab_security_command "")
set(collab_security_depends "")
if(WITH_COLLAB)
    set(collab_security_command COMMAND $<TARGET_FILE:test_collab_transport> COMMAND $<TARGET_FILE:test_collab_cap> COMMAND $<TARGET_FILE:test_collab_link> COMMAND $<TARGET_FILE:test_collab_lan>)
    list(APPEND collab_security_command COMMAND "${CMAKE_COMMAND}" -E env
        "TOMPOUCE_TEST_BINARY=$<TARGET_FILE:tompouce>"
        "${Python3_EXECUTABLE}" tests/test_collab_link_tui.py)
    set(collab_security_depends test_collab_transport test_collab_cap test_collab_link test_collab_lan)
    if(TARGET test_director_tls)
        list(APPEND collab_security_command COMMAND $<TARGET_FILE:test_director_tls>)
        list(APPEND collab_security_depends test_director_tls)
    endif()
endif()
add_custom_target(test-security
    COMMAND $<TARGET_FILE:test_mcp_security>
    COMMAND $<TARGET_FILE:test_websamp_security>
    COMMAND $<TARGET_FILE:test_collab_proto>
    ${collab_security_command}
    COMMAND $<TARGET_FILE:test_javascript> --prebake
    COMMAND "${Python3_EXECUTABLE}" tests/test_companion.py
    DEPENDS test_mcp_security test_websamp_security test_collab_proto ${collab_security_depends} test_javascript
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)
set(collab_link_security_sanitize_command "")
set(collab_link_security_sanitize_depends "")
if(TARGET test_collab_link_sanitize)
    set(collab_link_security_sanitize_command COMMAND $<TARGET_FILE:test_collab_link_sanitize>)
    set(collab_link_security_sanitize_depends test_collab_link_sanitize)
endif()
add_custom_target(test-security-sanitize
    COMMAND $<TARGET_FILE:test_mcp_security_sanitize>
    COMMAND $<TARGET_FILE:test_websamp_security_sanitize>
    COMMAND $<TARGET_FILE:test_javascript_sanitize> --prebake
    ${collab_link_security_sanitize_command}
    DEPENDS test_mcp_security_sanitize test_websamp_security_sanitize test_javascript_sanitize ${collab_link_security_sanitize_depends}
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)
set(LV2_SANITIZE_COMMAND)
set(LV2_SANITIZE_DEPENDENCY)
if(LILV_FOUND)
    set(LV2_SANITIZE_COMMAND COMMAND "${CMAKE_COMMAND}" -E env
        "LV2_PATH=${LV2_TEST_FIXTURE}"
        "TOMPOUCE_LV2_TEST_PLUGIN=urn:tompouce:test:gain"
        "TOMPOUCE_LV2_STATE=${LV2_TEST_STATE}"
        "TOMPOUCE_LV2_WORKER_SANITIZE=1"
        $<TARGET_FILE:test_lv2_worker_sanitize>)
    set(LV2_SANITIZE_DEPENDENCY tompouce_lv2_test_gain tompouce_lv2_test_midi)
    set(LIVE_LV2_SANITIZE_COMMAND COMMAND "${CMAKE_COMMAND}" -E env
        "LV2_PATH=${LV2_TEST_FIXTURE}"
        "TOMPOUCE_LV2_STATE=${LV2_TEST_STATE}"
        "TOMPOUCE_LV2_WORKER_SANITIZE=1"
        $<TARGET_FILE:test_live_lv2_sanitize>)
endif()
set(CARLA_SANITIZE_COMMAND COMMAND "${CMAKE_COMMAND}" -E env
    "TOMPOUCE_CARLA_TEST_HOST=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/carla-managed-sleep.sh"
    $<TARGET_FILE:test_carla_host_sanitize>)
set(COLLAB_SANITIZE_COMMAND "")
set(COLLAB_SANITIZE_DEPENDENCY "")
if(WITH_COLLAB)
    set(COLLAB_SANITIZE_COMMAND COMMAND $<TARGET_FILE:test_collab_transport_sanitize> COMMAND $<TARGET_FILE:test_collab_cap_sanitize> COMMAND $<TARGET_FILE:test_collab_link_sanitize>)
    set(COLLAB_SANITIZE_DEPENDENCY test_collab_transport_sanitize test_collab_cap_sanitize test_collab_link_sanitize)
endif()
add_custom_target(test-sanitize
    COMMAND $<TARGET_FILE:test_convolution_prepare_sanitize>
    COMMAND $<TARGET_FILE:test_stretch_sanitize>
    COMMAND $<TARGET_FILE:test_dsp_sanitize>
    COMMAND $<TARGET_FILE:test_audio_sanitize>
    COMMAND $<TARGET_FILE:test_audio_performance_sanitize>
    COMMAND $<TARGET_FILE:test_room_sanitize>
    COMMAND $<TARGET_FILE:test_duck_onset_sanitize>
    COMMAND $<TARGET_FILE:test_native_synth_sanitize>
    COMMAND $<TARGET_FILE:test_editor_sanitize>
    COMMAND $<TARGET_FILE:test_live_sliders_sanitize>
    COMMAND $<TARGET_FILE:test_csound_sanitize>
    COMMAND $<TARGET_FILE:test_midi_sanitize>
    COMMAND $<TARGET_FILE:test_gm_webaudiofont_sanitize>
    COMMAND $<TARGET_FILE:test_websamp_sanitize>
    COMMAND $<TARGET_FILE:test_js_worker_sanitize>
    COMMAND $<TARGET_FILE:test_lv2_sanitize>
    COMMAND $<TARGET_FILE:test_scheduler_collab_sanitize>
    ${COLLAB_SANITIZE_COMMAND}
    ${LV2_SANITIZE_COMMAND}
    ${LIVE_LV2_SANITIZE_COMMAND}
    ${CARLA_SANITIZE_COMMAND}
    DEPENDS test_convolution_prepare_sanitize test_stretch_sanitize test_dsp_sanitize test_audio_sanitize test_audio_performance_sanitize test_room_sanitize test_duck_onset_sanitize test_native_synth_sanitize test_editor_sanitize test_live_sliders_sanitize test_csound_sanitize test_midi_sanitize test_gm_webaudiofont_sanitize test_websamp_sanitize test_js_worker_sanitize test_lv2_sanitize test_lv2_worker_sanitize test_live_lv2_sanitize test_carla_host_sanitize test_scheduler_collab_sanitize ${LV2_SANITIZE_DEPENDENCY} ${COLLAB_SANITIZE_DEPENDENCY}
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL)
add_custom_target(test-terminal-sanitize
    COMMAND "${CMAKE_COMMAND}" -E env
        "TOMPOUCE_RENDER_TEST_BINARY=$<TARGET_FILE:test_terminal_render_sanitize>"
        "${Python3_EXECUTABLE}" tests/test_terminal_render_pty.py
    DEPENDS test_terminal_render_sanitize
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" USES_TERMINAL VERBATIM)
