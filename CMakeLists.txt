cmake_minimum_required(VERSION 3.20)
project(LightRecorder VERSION 1.4.0 LANGUAGES CXX RC)
if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "请使用带有 Windows 11 SDK 的 Visual Studio 2022 x64 工具链")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/W4;/permissive-;/EHsc;/bigobj;/Zc:__cplusplus>")
add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN WINVER=0x0A00 _WIN32_WINNT=0x0A00)
add_library(recording STATIC src/audio.cpp src/video.cpp src/clicks.cpp src/recorder.cpp src/sources.cpp src/segments.cpp src/merge.cpp
    src/popup_capture.cpp src/popup_blend.cpp)
target_include_directories(recording PUBLIC src)
# 构建时编译波纹着色器，程序运行时无需外部文件和着色器编译器。
get_filename_component(rc_bin "${CMAKE_RC_COMPILER}" DIRECTORY)
find_program(RECORDER_FXC fxc HINTS "${rc_bin}"
    "$ENV{WindowsSdkDir}/bin/$ENV{WindowsSDKVersion}/x64"
    "$ENV{WindowsSdkDir}/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64"
    "C:/Program Files (x86)/Windows Kits/10/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64")
if(RECORDER_FXC)
  foreach(stage vs ps)
    set(header "${CMAKE_CURRENT_BINARY_DIR}/click_${stage}.h")
    add_custom_command(OUTPUT "${header}"
      COMMAND "${RECORDER_FXC}" /nologo /T ${stage}_4_0 /E ${stage} /O3 /Fh "${header}"
              /Vn click_${stage} "${CMAKE_CURRENT_SOURCE_DIR}/src/clicks.hlsl"
      DEPENDS src/clicks.hlsl VERBATIM)
    target_sources(recording PRIVATE "${header}")
  endforeach()
  set(popup_header "${CMAKE_CURRENT_BINARY_DIR}/popup_ps.h")
  add_custom_command(OUTPUT "${popup_header}"
    COMMAND "${RECORDER_FXC}" /nologo /T ps_4_0 /E ps /O3 /Fh "${popup_header}"
            /Vn popup_ps "${CMAKE_CURRENT_SOURCE_DIR}/src/popup.hlsl"
    DEPENDS src/popup.hlsl VERBATIM)
  target_sources(recording PRIVATE "${popup_header}")
  target_include_directories(recording PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(recording PRIVATE RECORDER_CLICK_SHADER)
else()
  message(STATUS "未找到 Windows SDK 的 fxc，点击波纹使用软件合成")
endif()
target_link_libraries(recording PUBLIC d3d11 dxgi mf mfplat mfuuid mfreadwrite
    mmdevapi avrt ole32 propsys dwmapi user32 shell32 uuid winmm runtimeobject)
set(RECORDER_UI src/app.cpp src/session.cpp src/controls.cpp src/saving.cpp src/resolution.cpp src/picker.cpp src/app.rc src/app.manifest)
set(RECORDER_UI_LIBS recording gdiplus comctl32 uxtheme shlwapi delayimp)
add_executable(LightRecorder WIN32 ${RECORDER_UI})
target_link_libraries(LightRecorder PRIVATE ${RECORDER_UI_LIBS})
# Win7 缺少新 DPI、异步音频和 WinRT 接口。延迟到首次调用再解析，允许先显示系统版本提示。
# 图形和媒体组件同样延迟加载，缺少媒体功能包的 N 版系统也可以进入主界面。
target_link_options(LightRecorder PRIVATE
    /DELAYLOAD:user32.dll /DELAYLOAD:mmdevapi.dll
    /DELAYLOAD:api-ms-win-core-winrt-l1-1-0.dll /DELAYLOAD:api-ms-win-core-winrt-error-l1-1-1.dll
    /DELAYLOAD:d3d11.dll /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll)
set_target_properties(LightRecorder PROPERTIES OUTPUT_NAME "轻录屏")
option(RECORDER_TESTS "Build local verification tools" OFF)
if(RECORDER_TESTS)
  # 在新系统上也能独立验证不具备附属窗口接口时的采集与合成。
  option(RECORDER_FORCE_LEGACY_POPUPS "Test separate popup capture without session 6" OFF)
  if(RECORDER_FORCE_LEGACY_POPUPS)
    target_compile_definitions(recording PUBLIC RECORDER_FORCE_LEGACY_POPUPS)
  endif()
  enable_testing()
  add_executable(recorder_test tests/recorder_test.cpp src/session.cpp)
  target_link_libraries(recorder_test PRIVATE recording)
  add_test(NAME settings_and_mixer COMMAND recorder_test)
  option(RECORDER_LIVE_TESTS "Run recording tests on an unlocked Windows desktop" OFF)
  if(RECORDER_LIVE_TESTS)
    add_executable(ui_test tests/ui_test.cpp ${RECORDER_UI})
    target_link_libraries(ui_test PRIVATE ${RECORDER_UI_LIBS})
    add_test(NAME live_ui_paint COMMAND ui_test)
    set_tests_properties(live_ui_paint PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)
    # 显式启用才运行实录，使用测试窗口和独立目录，不把真实桌面或麦克风写入文件。
    foreach(mode resolution segments stress session)
      add_test(NAME live_${mode} COMMAND recorder_test ${mode} "${CMAKE_CURRENT_BINARY_DIR}/checks/${mode}")
      set_tests_properties(live_${mode} PROPERTIES RUN_SERIAL TRUE TIMEOUT 90)
    endforeach()
    foreach(mode monitor endpoint ripples popup)
      add_test(NAME live_${mode} COMMAND recorder_test ${mode})
      set_tests_properties(live_${mode} PROPERTIES RUN_SERIAL TRUE TIMEOUT 30)
    endforeach()
  endif()
endif()
