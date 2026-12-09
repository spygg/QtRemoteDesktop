set(AUDIO_CAPTURER AudioCapturer)
set(HEADERS audiocapturer.h)
set(SOURCES audiocapturer.cpp)

# 每个平台一份 run()：Windows 的实现保留在 audiocapturer.cpp 里（含大量
# WASAPI/COM 头文件），其他平台各自单独编译，互不牵连。
if(WIN32)
    # Windows 实现已在 audiocapturer.cpp 中
elseif(APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    find_library(SCREEN_CAPTURE_KIT ScreenCaptureKit)
    if(SCREEN_CAPTURE_KIT)
        # 与 systemsleepblocker 保持一致：project() 只声明了 C/CXX，.mm 需要
        # 显式启用 OBJCXX 并指定语言，否则 CMake 生成阶段会报"源文件类型未知"。
        enable_language(OBJCXX)
        list(APPEND SOURCES audiocapturer_mac.mm)
        set_source_files_properties(audiocapturer_mac.mm PROPERTIES
            COMPILE_FLAGS "-x objective-c++ -fobjc-arc"
            LANGUAGE OBJCXX)
    else()
        list(APPEND SOURCES audiocapturer_stub.cpp)
        message(STATUS "AudioCapturer: ScreenCaptureKit not found, macOS audio disabled")
    endif()
elseif(ANDROID)
    list(APPEND SOURCES audiocapturer_android.cpp)
elseif(UNIX AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND SOURCES audiocapturer_linux.cpp)
else()
    list(APPEND SOURCES audiocapturer_stub.cpp)
endif()

add_library(${AUDIO_CAPTURER} STATIC ${HEADERS} ${SOURCES})
target_include_directories(${AUDIO_CAPTURER} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Core)
target_link_libraries(${AUDIO_CAPTURER} PUBLIC Qt${QT_VERSION_MAJOR}::Core)

if(WIN32)
    # WASAPI / MMDevice API 全是 COM 虚表调用：只静态链接 XP 也有的 ole32，
    # 不导入 mmdevapi.dll（XP 没有该 DLL，静态导入会让进程在 XP 上加载失败）。
    target_link_libraries(${AUDIO_CAPTURER} PUBLIC ole32)
endif()

if(APPLE AND SCREEN_CAPTURE_KIT)
    find_library(CORE_MEDIA CoreMedia)
    find_library(CORE_AUDIO CoreAudio)
    find_library(FOUNDATION_LIB Foundation)
    # 弱链接 ScreenCaptureKit：部署目标是 10.14/11.0，低版本上不能因为
    # 加载不到该框架而启动失败；运行时用 @available(macOS 13.0, *) 判断。
    target_link_libraries(${AUDIO_CAPTURER} PUBLIC
        ${CORE_MEDIA} ${CORE_AUDIO} ${FOUNDATION_LIB}
        "-Wl,-weak_framework,ScreenCaptureKit")
endif()
