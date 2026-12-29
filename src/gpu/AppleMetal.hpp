#pragma once

#include <Geode/platform/cplatform.h>

#if defined(GEODE_IS_IOS) || defined(GEODE_IS_MACOS)
#define FEATHER_APPLE_METAL
#endif

#if defined(FEATHER_APPLE_METAL) || defined(GEODE_IS_ANDROID)
#define FEATHER_MOBILE_REPLAY
#ifdef GEODE_IS_ANDROID
#define FEATHER_REPLAY_NAME "GLES"
#else
#define FEATHER_REPLAY_NAME "Metal"
#endif
#endif
