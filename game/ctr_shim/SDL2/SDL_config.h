// Minimal SDL configuration for the Nintendo 3DS build.
// SDL itself is not available on the 3DS: only SDL's header declarations are
// used so the PC port's code compiles; the few functions it calls are provided
// by ctr_sdl.cpp.
#ifndef SDL_config_h_
#define SDL_config_h_

#include "SDL_platform.h"

#define HAVE_STDARG_H 1
#define HAVE_STDDEF_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_MATH_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_CTYPE_H 1
#define HAVE_LIBC 1

#define SDL_AUDIO_DISABLED 0
#define SDL_VIDEO_OPENGL 1

#endif
