cmake_minimum_required(VERSION 3.25)

option(ENABLE_VCPKG "Enable the vcpkg package manager" ON)
option(MACOS_BUNDLE "The executable when built on macOS will be created as an application bundle" OFF)
option(ALLOW_PORTABLE "Allow Cemu to be run in portable mode" ON)

# used by CI script to set version:
set(EMULATOR_VERSION_MAJOR "0" CACHE STRING "")
set(EMULATOR_VERSION_MINOR "0" CACHE STRING "")
set(EMULATOR_VERSION_PATCH "0" CACHE STRING "")

set(THREADS_PREFER_PTHREAD_FLAG true) # needs to be set before vcpkg

execute_process(
		COMMAND git log --format=%h -1
		WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
		OUTPUT_VARIABLE GIT_HASH
		OUTPUT_STRIP_TRAILING_WHITESPACE
)
add_definitions(-DEMULATOR_HASH=${GIT_HASH})

if (ENABLE_VCPKG)
	# check if vcpkg is shallow and unshallow it if necessary
	execute_process(
	COMMAND git rev-parse --is-shallow-repository
	WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/dependencies/vcpkg
	OUTPUT_VARIABLE is_vcpkg_shallow
	OUTPUT_STRIP_TRAILING_WHITESPACE
    )

	if(is_vcpkg_shallow STREQUAL "true")
		message(STATUS "vcpkg is shallow. Unshallowing it now...")
		execute_process(
			COMMAND git fetch --unshallow
			WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/dependencies/vcpkg"
			RESULT_VARIABLE result
			OUTPUT_VARIABLE output
		)
	endif()

	if(UNIX AND NOT APPLE AND NOT VCPKG_TARGET_ANDROID)
		set(VCPKG_OVERLAY_PORTS "${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports_linux;${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports")
	elseif(APPLE)
		set(VCPKG_OVERLAY_PORTS "${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports_mac;${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports")
	elseif(WIN32)
		set(VCPKG_OVERLAY_PORTS "${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports_win;${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports")
	endif()

	if(VCPKG_TARGET_ANDROID)
		message("Configuring for Android with ABI ${ANDROID_ABI}")
		if(ANDROID_ABI MATCHES "arm64-v8a")
			set(VCPKG_TARGET_TRIPLET "arm64-android" CACHE STRING "" FORCE)
		elseif(ANDROID_ABI MATCHES "x86_64")
			set(VCPKG_TARGET_TRIPLET "x64-android" CACHE STRING "" FORCE)
		else()
			message(FATAL_ERROR "Unsupported ANDROID_ABI '${ANDROID_ABI}'")
		endif()
		set(ENV{ANDROID_NDK_HOME} ${ANDROID_NDK})
		set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE ${ANDROID_NDK}/build/cmake/android.toolchain.cmake)
	endif()

	set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/dependencies/vcpkg/scripts/buildsystems/vcpkg.cmake")
	# Set this so that all the various find_package() calls don't need an explicit
	# CONFIG option
	set(CMAKE_FIND_PACKAGE_PREFER_CONFIG TRUE)
	if (WIN32)
		set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "")
	endif()
endif()

project(Cemu VERSION 2.0.0)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(CEMU_NO_DEBUG_ASSERT "Disable CEMU_DEBUG_ASSERT in Debug builds (release-equivalent asserts)" OFF)
add_compile_definitions($<$<AND:$<CONFIG:Debug>,$<NOT:$<BOOL:${CEMU_NO_DEBUG_ASSERT}>>>:CEMU_DEBUG_ASSERT>) # if build type is debug, set CEMU_DEBUG_ASSERT

add_definitions(-DEMULATOR_VERSION_MAJOR=${EMULATOR_VERSION_MAJOR})
add_definitions(-DEMULATOR_VERSION_MINOR=${EMULATOR_VERSION_MINOR})
add_definitions(-DEMULATOR_VERSION_PATCH=${EMULATOR_VERSION_PATCH})

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# enable link time optimization for release builds
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)

if (MSVC)
	set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT CemuBin)
	# floating point model: precise, fiber safe optimizations
	add_compile_options(/EHsc /fp:precise)
	if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
		# Speeds up static linking (especially helpful in incremental compilation)
		if((CMAKE_LINKER MATCHES ".*lld-link.*") AND (CMAKE_AR MATCHES ".*llvm-lib.*"))
			set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY STATIC_LIBRARY_OPTIONS /llvmlibthin)
		endif()
  	else()
	  add_compile_options(/GT)
	endif()
	# enable additional optimization flags for release builds
	add_compile_options($<$<CONFIG:Release,RelWithDebInfo>:/Oi>) # enable intrinsic functions
	add_compile_options($<$<CONFIG:Release,RelWithDebInfo>:/Ot>) # favor speed
endif()

if(CMAKE_GENERATOR STREQUAL "Xcode")
	set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY XCODE_STARTUP_PROJECT CemuBin)
endif()

if (APPLE)
    enable_language(OBJC OBJCXX)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.4")
endif()

if (UNIX AND NOT APPLE)
	option(ENABLE_WAYLAND "Build with Wayland support" ON)
	option(ENABLE_FERAL_GAMEMODE "Enables Feral Interactive GameMode Support" ON)
	option(ENABLE_BLUEZ "Build with Bluez support" ON)
endif()

if (APPLE)
    set(ENABLE_METAL_DEFAULT ON)
	set(ENABLE_OPENGL_DEFAULT OFF)
else()
    set(ENABLE_METAL_DEFAULT OFF)
	set(ENABLE_OPENGL_DEFAULT ON)
endif()

option(ENABLE_OPENGL "Enables the OpenGL backend" ${ENABLE_OPENGL_DEFAULT})
option(ENABLE_VULKAN "Enables the Vulkan backend" ON)
option(ENABLE_METAL "Enables the Metal backend" ${ENABLE_METAL_DEFAULT})
option(ENABLE_DISCORD_RPC "Enables the Discord Rich Presence feature" ON)

if (ENABLE_METAL AND NOT APPLE)
    message(FATAL_ERROR "Metal backend is only supported on Apple platforms")
endif()

# input backends
if (WIN32)
	option(ENABLE_XINPUT "Enables the usage of XInput" ON)
	option(ENABLE_DIRECTINPUT "Enables the usage of DirectInput" ON)
	add_compile_definitions(HAS_DIRECTINPUT)
endif()

option(ENABLE_HIDAPI "Build with HIDAPI" ON)
option(ENABLE_SDL "Enables the SDLController backend" ON)
option(ENABLE_LIBUSB "Build with libusb support" ON)

if (ENABLE_LIBUSB)
	add_compile_definitions(HAS_LIBUSB)
endif()

# audio backends
if (WIN32)
	option(ENABLE_DIRECTAUDIO "Enables the directaudio backend" ON)
	option(ENABLE_XAUDIO "Enables the xaudio backend" ON)
endif()
option(ENABLE_CUBEB "Enabled cubeb backend" ON)

option(ENABLE_WXWIDGETS "Build with wxWidgets UI (Currently required)" ON)

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Third-party dependencies, vendored in dependencies/ (no vcpkg).
# zlib comes from the NDK sysroot; TLS/crypto is vendored BoringSSL
# (pinned commit, see dependencies/boringssl/PIN.txt), built in-tree.
# ---------------------------------------------------------------------------
set(VENDORED "${CMAKE_CURRENT_SOURCE_DIR}/dependencies")

find_package(ZLIB REQUIRED) # NDK sysroot libz
if(NOT TARGET ZLIB::ZLIB AND TARGET ZLIB::ZLIBSTATIC)
    add_library(ZLIB::ZLIB ALIAS ZLIB::ZLIBSTATIC)
endif()

# build every third-party lib static (single .so emulator)
set(BUILD_SHARED_LIBS OFF)
# CMake 4.x removed compatibility with cmake_minimum_required < 3.5; some
# vendored libs (rapidjson 1.1.0) declare older versions.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

# BoringSSL (pinned, built in-tree, pure CMake). Engine sources and curl both
# consume it through OpenSSL::Crypto / OpenSSL::SSL names; curl auto-detects
# BoringSSL via OPENSSL_IS_BORINGSSL and takes its own code paths.
set(BORINGSSL_DIR "${VENDORED}/boringssl")
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BORINGSSL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${BORINGSSL_DIR}" "${CMAKE_BINARY_DIR}/thirdparty/boringssl" EXCLUDE_FROM_ALL)
# global include path: several PCH-using targets include openssl headers
# without linking the OpenSSL:: targets (same pattern as glm above)
include_directories("${BORINGSSL_DIR}/include")
# engine md5 shim uses the backend's MD5_* instead of its bundled implementation
add_compile_definitions(HAVE_OPENSSL)
# vendored rapidjson mis-detects C++11 on new clang (__has_feature(cxx_noexcept) removed)
add_compile_definitions(RAPIDJSON_HAS_CXX11=1)
if(NOT TARGET OpenSSL::Crypto)
    add_library(OpenSSL::Crypto ALIAS crypto)
endif()
if(NOT TARGET OpenSSL::SSL)
    add_library(OpenSSL::SSL ALIAS ssl)
endif()
# curl's try_compile probes cannot see the in-tree OpenSSL:: aliases above;
# pre-seed their results (all verified against this pinned BoringSSL).
set(HAVE_BORINGSSL ON)      # OPENSSL_IS_BORINGSSL in openssl/base.h
set(HAVE_AWSLC OFF)         # no OPENSSL_IS_AWSLC
set(HAVE_LIBRESSL OFF)      # no LIBRESSL_VERSION_NUMBER
set(HAVE_SSL_SET0_WBIO ON)  # SSL_set0_wbio exists
set(HAVE_OPENSSL_SRP OFF)   # BoringSSL has no SRP (feature disabled)

# glm is header-only here; the global include path is required because several
# PCH-using targets (e.g. CemuResource) include glm/glm.hpp without linking it.
set(GLM_BUILD_LIBRARY OFF CACHE BOOL "" FORCE)
set(GLM_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLM_BUILD_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory("${VENDORED}/glm" "${CMAKE_BINARY_DIR}/thirdparty/glm" EXCLUDE_FROM_ALL) # glm::glm
include_directories("${VENDORED}/glm")
add_subdirectory("${VENDORED}/fmt" "${CMAKE_BINARY_DIR}/thirdparty/fmt" EXCLUDE_FROM_ALL) # fmt::fmt
include_directories("${VENDORED}/fmt/include")
add_subdirectory("${VENDORED}/pugixml" "${CMAKE_BINARY_DIR}/thirdparty/pugixml" EXCLUDE_FROM_ALL)
include_directories("${VENDORED}/pugixml/src")
# Vulkan renderer uses glslang/rapidjson headers without linking their targets
include_directories("${VENDORED}/glslang")
include_directories("${VENDORED}/rapidjson/include")
if(NOT TARGET pugixml::pugixml)
    add_library(pugixml::pugixml ALIAS pugixml)
endif()

# rapidjson is header-only; its 1.1.0 CMakeLists is incompatible with modern
# CMake, so just provide the include dir and a namespaced ALIAS target.
set(RAPIDJSON_INCLUDE_DIRS "${VENDORED}/rapidjson/include")
if(NOT TARGET RapidJSON::rapidjson)
    add_library(rapidjson_iface INTERFACE)
    target_include_directories(rapidjson_iface INTERFACE "${VENDORED}/rapidjson/include")
    add_library(RapidJSON::rapidjson ALIAS rapidjson_iface)
endif()

# Boost subset via the superproject CMake (Boost::<lib> targets)
set(BOOST_INCLUDE_LIBRARIES "program_options;filesystem;nowide;context;iostreams;algorithm;optional;signals2;ptr-container;static-string;tokenizer;container;random" CACHE STRING "" FORCE)
set(BOOST_ENABLE_PYTHON OFF CACHE BOOL "" FORCE)
add_subdirectory("${VENDORED}/boost" "${CMAKE_BINARY_DIR}/thirdparty/boost" EXCLUDE_FROM_ALL)

# zstd (static)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${VENDORED}/zstd/build/cmake" "${CMAKE_BINARY_DIR}/thirdparty/zstd" EXCLUDE_FROM_ALL)
# minimal config so find_package(zstd CONFIG) (used by ZArchive) resolves to
# the in-tree target. zstd_DIR is set explicitly because the NDK toolchain
# re-roots find_package searches into the sysroot.
set(zstd_DIR "${VENDORED}/zstd-config" CACHE PATH "" FORCE)
list(APPEND CMAKE_PREFIX_PATH "${VENDORED}/zstd-config")
if(NOT TARGET zstd::zstd)
    add_library(zstd::zstd ALIAS libzstd_static)
endif()

# libpng (static, uses sysroot zlib)
set(PNG_TESTS OFF CACHE BOOL "" FORCE)
set(PNG_TOOLS OFF CACHE BOOL "" FORCE)
set(PNG_EXECUTABLES OFF CACHE BOOL "" FORCE)
set(PNG_SHARED OFF CACHE BOOL "" FORCE)
set(PNG_STATIC ON CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
add_subdirectory("${VENDORED}/libpng" "${CMAKE_BINARY_DIR}/thirdparty/libpng" EXCLUDE_FROM_ALL)
if(NOT TARGET PNG::PNG)
    add_library(PNG::PNG ALIAS png_static)
endif()

# libzip (static; optional compressors off — zstd/bzip2/lzma not vendored)
set(ENABLE_ZSTD OFF CACHE BOOL "" FORCE)
set(ENABLE_BZIP2 OFF CACHE BOOL "" FORCE)
set(ENABLE_LZMA OFF CACHE BOOL "" FORCE)
set(ENABLE_OPENSSL OFF CACHE BOOL "" FORCE)
set(BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(BUILD_REGRESS OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_DOC OFF CACHE BOOL "" FORCE)
add_subdirectory("${VENDORED}/libzip" "${CMAKE_BINARY_DIR}/thirdparty/libzip" EXCLUDE_FROM_ALL)
if(NOT TARGET libzip::zip)
    add_library(libzip::zip ALIAS zip)
endif()

# curl (static, OpenSSL for TLS)
set(CURL_USE_OPENSSL ON CACHE BOOL "" FORCE)
set(CURL_ENABLE_EXPORT_TARGET OFF CACHE BOOL "" FORCE)  # export set can't reference in-tree ssl/crypto targets
set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
set(CURL_BROTLI OFF CACHE BOOL "" FORCE)
set(CURL_ZSTD OFF CACHE BOOL "" FORCE)
set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
set(BUILD_LIBCURL_DOCS OFF CACHE BOOL "" FORCE)
set(ENABLE_CURL_MANUAL OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF)
add_subdirectory("${VENDORED}/curl" "${CMAKE_BINARY_DIR}/thirdparty/curl" EXCLUDE_FROM_ALL)
if(NOT TARGET CURL::libcurl)
    add_library(CURL::libcurl ALIAS libcurl_static)
endif()

# glslang (static, no SPIRV-Tools: ENABLE_OPT=OFF)
set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL ON CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINEXE OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
set(SKIP_GLSLANG_INSTALL ON CACHE BOOL "" FORCE)
set(ENABLE_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${VENDORED}/glslang" "${CMAKE_BINARY_DIR}/thirdparty/glslang" EXCLUDE_FROM_ALL)
if(NOT TARGET glslang::glslang)
    add_library(glslang::glslang ALIAS glslang)
endif()
if(NOT TARGET glslang::SPIRV)
    add_library(glslang::SPIRV ALIAS SPIRV)
endif()
set(glslang_VERSION "15.1.0")

if(ENABLE_SDL)
	find_package(SDL3 REQUIRED CONFIG REQUIRED COMPONENTS SDL3)
	add_compile_definitions(HAS_SDL)
endif()

# glslang versions older than 11.11.0 define targets without a namespace
if (NOT TARGET glslang::SPIRV AND TARGET SPIRV)
	add_library(glslang::SPIRV ALIAS SPIRV)
endif()

if (UNIX AND NOT APPLE AND NOT ANDROID)
	find_package(X11 REQUIRED)
	if (ENABLE_WAYLAND)
		find_package(Wayland REQUIRED Client)
		find_package(WaylandScanner REQUIRED)
		find_package(WaylandProtocols 1.15 REQUIRED)

		ecm_add_wayland_client_protocol(WAYLAND_PROTOCOL_SRCS
			PROTOCOL "${WaylandProtocols_DATADIR}/stable/viewporter/viewporter.xml"
			BASENAME viewporter)
		add_library(CemuWaylandProtocols STATIC ${WAYLAND_PROTOCOL_SRCS})
		target_include_directories(CemuWaylandProtocols PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
		target_include_directories(CemuWaylandProtocols PRIVATE ${Wayland_INCLUDE_DIRS})
		add_compile_definitions(HAS_WAYLAND)
	endif()
	find_package(GTK3 REQUIRED)

	if(ENABLE_BLUEZ)
		find_package(bluez REQUIRED)
		set(HAS_WIIMOTE ON)
		add_compile_definitions(HAS_BLUEZ)
	endif()

endif()

if (ENABLE_VULKAN)
	# Vulkan headers come from the NDK sysroot (1.3.275); the vendored
	# Vulkan-Headers 1.4.354 copy was verified unnecessary and removed.
	add_compile_definitions(ENABLE_VULKAN)
	add_compile_definitions(VK_NO_PROTOTYPES)
endif()

if (ENABLE_OPENGL)
	find_package(OpenGL REQUIRED)
	add_compile_definitions(ENABLE_OPENGL)
endif()

if (ENABLE_METAL)
    include_directories(${CMAKE_SOURCE_DIR}/dependencies/metal-cpp)

    add_compile_definitions(ENABLE_METAL)
endif()

if (ENABLE_DISCORD_RPC)
	add_compile_definitions(ENABLE_DISCORD_RPC)
endif()

if (ENABLE_HIDAPI)
	set(HAS_WIIMOTE ON)
	add_compile_definitions(HAS_HIDAPI)
endif ()

if (HAS_WIIMOTE)
	add_compile_definitions(HAS_WIIMOTE=1)
endif ()

if(UNIX AND NOT APPLE AND NOT ANDROID)
	if(ENABLE_FERAL_GAMEMODE)
		add_compile_definitions(ENABLE_FERAL_GAMEMODE)
		add_subdirectory(dependencies/gamemode EXCLUDE_FROM_ALL)
		target_include_directories(gamemode INTERFACE ./dependencies/gamemode/lib)
	endif()
endif()

if (ENABLE_WXWIDGETS)
	find_package(wxWidgets 3.3 REQUIRED COMPONENTS base core gl propgrid xrc)
endif()

if (ENABLE_CUBEB)
	if (NOT ENABLE_VCPKG)
	    find_package(cubeb)
	endif()
	if (NOT cubeb_FOUND)
		option(BUILD_TESTS "" OFF)
		option(BUILD_TOOLS "" OFF)
		option(BUNDLE_SPEEX "" OFF)
		set(USE_WINMM OFF CACHE BOOL "")
		add_subdirectory("dependencies/cubeb" EXCLUDE_FROM_ALL SYSTEM)
		set_property(TARGET cubeb PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		add_library(cubeb::cubeb ALIAS cubeb)
	endif()
	add_compile_definitions("HAS_CUBEB=1")
endif()

add_subdirectory("dependencies/ih264d" EXCLUDE_FROM_ALL)

if (CMAKE_OSX_ARCHITECTURES)
	set(CEMU_ARCHITECTURE ${CMAKE_OSX_ARCHITECTURES})
else()
	set(CEMU_ARCHITECTURE ${CMAKE_SYSTEM_PROCESSOR})
endif()
if(CEMU_ARCHITECTURE MATCHES "(aarch64)|(AARCH64)|(arm64)|(ARM64)")
	add_subdirectory("dependencies/xbyak_aarch64" EXCLUDE_FROM_ALL)
endif()

find_package(ZArchive QUIET)
if (NOT ZArchive_FOUND)
	add_subdirectory("dependencies/ZArchive" EXCLUDE_FROM_ALL)
endif()

if(ANDROID)
	if(CEMU_ARCHITECTURE MATCHES "(aarch64)|(AARCH64)")
		add_subdirectory("dependencies/libadrenotools" EXCLUDE_FROM_ALL)
	endif()
	add_subdirectory("dependencies/stb" EXCLUDE_FROM_ALL)
endif()

add_subdirectory(src)

