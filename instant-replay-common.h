#pragma once
#define _DEFAULT_SOURCE 1
#define _POSIX_C_SOURCE 202405L
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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
