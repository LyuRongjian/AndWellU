#pragma once

// Minimal replacement for boost/predef platform macros.
// Values are 1/0 so they can be used in #if expressions like the originals.

#if defined(_WIN32) || defined(_WIN64)
#define BOOST_OS_WINDOWS 1
#else
#define BOOST_OS_WINDOWS 0
#endif

#if defined(__linux__)
#define BOOST_OS_LINUX 1
#else
#define BOOST_OS_LINUX 0
#endif

#if defined(__APPLE__)
#define BOOST_OS_MACOS 1
#else
#define BOOST_OS_MACOS 0
#endif

#if defined(__unix__) || defined(__linux__) || defined(__APPLE__)
#define BOOST_OS_UNIX 1
#else
#define BOOST_OS_UNIX 0
#endif

#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define BOOST_OS_BSD 1
#else
#define BOOST_OS_BSD 0
#endif

#if defined(__ANDROID__)
#define BOOST_PLAT_ANDROID 1
#else
#define BOOST_PLAT_ANDROID 0
#endif
