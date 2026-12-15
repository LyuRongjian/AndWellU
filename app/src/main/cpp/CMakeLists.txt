add_library(AndWellUAndroid SHARED
        AndroidFilesystemCallbacks.cpp
        AndroidInputHelpers.cpp
        CompressTitleCallbacks.cpp
        GameTitleLoader.cpp
        H264DecBackendMC.cpp
        Image.cpp
        JNIUtils.cpp
        MovieSurface.cpp
        NativeAccount.cpp
        NativeActiveSettings.cpp
        NativeEmulatedUSBDevices.cpp
        NativeEmulation.cpp
        NativeGameTitles.cpp
        NativeGraphicPacks.cpp
        NativeInput.cpp
        NativeLatteDrawProbe.cpp
        NativeLib.cpp
        NativeLocalization.cpp
        NativeLogging.cpp
        NativeSettings.cpp
        NativeSwkbd.cpp
        NativeTextProbe.cpp
        WuaConverter.cpp
)

cemu_use_precompiled_header(AndWellUAndroid)

target_link_libraries(AndWellUAndroid PRIVATE
        -landroid
        -lmediandk
        CemuCommon
        CemuAudio
        CemuComponents
        CemuCafe
        CemuBin
        CemuGui
        ZArchive::zarchive
        stb
)
