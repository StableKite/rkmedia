#ifndef EASYMEDIA_EXPORT_H_
#define EASYMEDIA_EXPORT_H_

#if defined(_WIN32)
#if defined(EASYMEDIA_BUILD_DLL)
#define _API __declspec(dllexport)
#elif defined(EASYMEDIA_USE_DLL)
#define _API __declspec(dllimport)
#else
#define _API
#endif
#define _LOCAL
#else
#define _API __attribute__((visibility("default")))
#define _LOCAL __attribute__((visibility("hidden")))
#endif

#if defined(__GNUC__) || defined(__clang__)
#define _UNUSED __attribute__((unused))
#else
#define _UNUSED
#endif

#endif
