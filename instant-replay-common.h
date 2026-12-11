#pragma once
#define _DEFAULT_SOURCE 1
#define _POSIX_C_SOURCE 202405L
#include <linux/limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define PROJECT_PATH_NAME "/instant-replay"
#define DESTINATION "org.freedesktop.portal.Desktop"
#define PATH "/org/freedesktop/portal/desktop"
#define INTERFACE "org.freedesktop.portal.ScreenCast"
#define CREATE_SESSION_TOKEN "session_token"
#define SELECT_SOURCES_TOKEN "source_select_token"
#define CAPTURE_STARTED_TOKEN "capture_token"
#define PATH_MAX_LENGTH 128
#define RESTORE_TOKEN_FILE "restore_token"
#define RESTORE_TOKEN_MAX_LENGTH 512
#define VIDEO_BITRATE 10'000'000
#define AUDIO_BITRATE 96'000

// target.object matches node.name or object.path, not node.description.
// Descriptions: "XONAR SOUND CARD Analog Stereo" / "Easy Effects Source".
#define TARGET_OUTPUT_NODE "alsa_output.usb-ASUSTeK_XONAR_SOUND_CARD-00.analog-stereo"
#define TARGET_INPUT_NODE "easyeffects_source"
#define TARGET_INPUT_NODE_VOLUME 30.0f

#define AUDIO_CHANNELS 2
#define AUDIO_SAMPLE_RATE 48000
#define AUDIO_FRAME_BYTES (AUDIO_CHANNELS * (u32)sizeof(f32))

// Replay ring sizes, in MiB.
#define RING_BUFFER_VIDEO_SIZE 1024
#define RING_BUFFER_MIXED_AUDIO_SIZE 24
#define RING_BUFFER_OUTPUT_AUDIO_SIZE 24
#define RING_BUFFER_INPUT_AUDIO_SIZE 24

#define REPLAY_RECORD_PAD (1u << 31)
#define REPLAY_RECORD_ALIGN 64
#define REPLAY_HUGE_PAGE (2u * 1024u * 1024u)

// The keyframe list is a fixed-size ring as well; 1024 MiB of video at
// 10 Mbps is roughly 819 s, so even a keyframe every half second needs fewer
// than 2000 entries.
#define RING_BUFFER_VIDEO_KEYFRAME_COUNT 8192

// Roughly one keyframe per second at the capture time base (about 144 Hz).
// #define REPLAY_VIDEO_GOP_FRAMES 144
#define REPLAY_VIDEO_GOP_FRAMES 120

// Frames preallocated in the NV12 encoder pool. The encoder runs with
// async_depth 2 and libplacebo holds one frame, so 8 keeps allocation out of
// the capture path without reserving the 20 frames the old default did.
#define REPLAY_VIDEO_FRAME_POOL_SIZE 8

// Upper bound requested from the portal. Without this the compositor falls
// back to the output refresh rate, ignoring the variable-framerate field.
#define REPLAY_VIDEO_MAX_FRAMERATE 60

#define REPLAY_OUTPUT_PREFIX "replay-"

typedef int8_t i8;
typedef uint8_t u8;
typedef char c8;
typedef uint16_t u16;
typedef int16_t i16;
typedef uint32_t u32;
typedef int32_t i32;
typedef uint64_t u64;
typedef int64_t i64;
typedef float f32;
typedef double f64;
#define internal static
#define global static
#define persist static

#define likely(x) __builtin_expect((x), 1)
#define unlikely(x) __builtin_expect((x), 0)

#define MIN(a, b) (a > b ? b : a)
#define MAX(a, b) (a < b ? b : a)

#define STRINGIFY_(x) #x
#define STRINGIFY(x) STRINGIFY_(x)
#define GET_MACRO(_1, _2, NAME, ...) NAME

#define call_write_stderr_c_string_and_exit(str)                                                                                                                                                       \
  {                                                                                                                                                                                                    \
    u32 to_write = sizeof(str) - 1;                                                                                                                                                                    \
    do {                                                                                                                                                                                               \
      i64 write_stderr_ret = write(STDERR_FILENO, str, sizeof(str) - 1);                                                                                                                               \
      if (unlikely(write_stderr_ret == -1)) {                                                                                                                                                          \
        exit(1);                                                                                                                                                                                       \
      }                                                                                                                                                                                                \
      to_write -= write_stderr_ret;                                                                                                                                                                    \
    } while (to_write);                                                                                                                                                                                \
    exit(1);                                                                                                                                                                                           \
  }

#define expect(...) GET_MACRO(__VA_ARGS__, expect_msg, expect_no_msg)(__VA_ARGS__)

#define expect_no_msg(expr)                                                                                                                                                                            \
  do {                                                                                                                                                                                                 \
    if (unlikely(!(expr))) {                                                                                                                                                                           \
      call_write_stderr_c_string_and_exit("Error at " __FILE_NAME__ ":" STRINGIFY(__LINE__) "\n");                                                                                                     \
    }                                                                                                                                                                                                  \
  } while (0)

#define expect_msg(expr, msg)                                                                                                                                                                          \
  do {                                                                                                                                                                                                 \
    if (unlikely(!(expr))) {                                                                                                                                                                           \
      call_write_stderr_c_string_and_exit("Error at " __FILE_NAME__ ":" STRINGIFY(__LINE__) ", " msg "\n");                                                                                            \
    }                                                                                                                                                                                                  \
  } while (0)

#define expect_errno(expr, msg)                                                                                                                                                                        \
  do {                                                                                                                                                                                                 \
    if (unlikely(!(expr))) {                                                                                                                                                                           \
      perror(msg);                                                                                                                                                                                     \
      exit(1);                                                                                                                                                                                         \
    }                                                                                                                                                                                                  \
  } while (0)

#define todo                                                                                                                                                                                           \
  do {                                                                                                                                                                                                 \
    call_write_stderr_c_string_and_exit("Not implimented at " __FILE_NAME__ ":" STRINGIFY(__LINE__) "\n");                                                                                             \
  } while (0)

struct Arena {
  void *base;
  void *cur;
  void *max;
};

internal void *push_align(struct Arena *arena, u64 size) {
  void *ret = (void *)(((u64)arena->cur + (_Alignof(max_align_t) - 1)) & ~(_Alignof(max_align_t) - 1));
  arena->cur = (u8 *)ret + size;
  if (unlikely(arena->cur > arena->max)) {
    fprintf(stderr, "Out of space!!!!\n");
    exit(1);
  }
  return ret;
}

internal void *push(struct Arena *arena, u64 size) {
  void *ret = arena->cur;
  arena->cur = (u8 *)ret + size;
  if (unlikely(arena->cur > arena->max)) {
    fprintf(stderr, "Out of space!!!!\n");
    exit(1);
  }
  return ret;
}

internal void pop_all(struct Arena *arena) {
  arena->cur = arena->base;
}
