#define _DEFAULT_SOURCE 1
#define _POSIX_C_SOURCE 202405L
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <pipewire/core.h>
#include <pipewire/pipewire.h>
#include <pipewire/stream.h>
#include <pipewire/thread-loop.h>

#include <spa/debug/types.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/dynamic.h>

#include <systemd/sd-bus-protocol.h>
#include <systemd/sd-bus.h>

#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>

#include <libdrm/drm_fourcc.h>

#include "instant-replay-common.h"
#include "xdg-base-directory.h"

internal u64 monotonic_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (u64)ts.tv_sec * (u64)SPA_NSEC_PER_SEC + (u64)ts.tv_nsec;
}

struct FFmpegVideoData {
  AVCodecContext *avctx;
  AVRational time_base;
  AVBufferRef *device_ref;
  AVBufferRef *frames_ref;
  AVBufferRef *src_frames_ref;
  AVFrame *drm_frame;
  AVFrame *nv12_frame;
  AVDRMFrameDescriptor drm_desc;
  AVPacket *pkt;
  AVStream *out_stream;
  AVFilterGraph *filter_graph;
  AVFilterContext *buffersrc_ctx;
  AVFilterContext *convert_ctx;
  AVFilterContext *buffersink_ctx;
};

struct PipeWireVideoData {
  sd_bus *bus;
  u64 pipewire_serial;
  i32 fd;
  _Atomic u32 format_negotiated;
  struct pw_core *core;
  struct pw_registry *registry;
  struct pw_stream *stream;
  struct pw_context *context;
  struct spa_hook stream_listener;
  struct spa_hook core_listener;
  struct spa_video_info format;
  u32 width;
  u32 height;
};

struct FFmpegAudioData {
  AVCodecContext *avctx;
  AVFrame *frame;
  AVPacket *pkt;
  AVStream *out_stream;
  // Interleaved F32 samples. For the stems this is the captured source FIFO;
  // for the mixed track it holds post-limiter samples. PipeWire hands out
  // arbitrary chunk sizes and the limiter emits arbitrary frame sizes, so both
  // have to be reframed into exact Opus frames.
  f32 *fifo;
  u32 fifo_capacity;
  u32 fifo_start;
  u32 fifo_length;
  i64 pts_base;
  u64 samples_sent;
  u32 started;
};

struct AudioLimiter {
  AVFilterGraph *graph;
  AVFilterContext *buffersrc_ctx;
  AVFilterContext *buffersink_ctx;
  AVFrame *in_frame;
  AVFrame *out_frame;
  u64 samples_in;
};

struct PipeWireAudioData {
  struct pw_stream *stream;
  struct spa_hook stream_listener;
  enum spa_audio_format format;
  _Atomic u32 rate;
};

struct PipeWireAudioCore {
  struct pw_thread_loop *thread_loop;
  struct pw_context *context;
  struct pw_core *core;
  struct pw_registry *registry;
  struct spa_hook core_listener;
};

struct Data;

struct AudioSource {
  struct Data *d;
  struct PipeWireAudioData pw;
  struct FFmpegAudioData *stem;
  const c8 *name;
  _Atomic i64 first_ns;
  u64 pending_drop;
  _Atomic u64 last_delivery_ns;
  u32 seen;
  u32 aligned;
};

struct Data {
  struct FFmpegVideoData ffmpeg_video;
  struct FFmpegAudioData ffmpeg_audio_mixed;
  struct FFmpegAudioData ffmpeg_audio_output;
  struct FFmpegAudioData ffmpeg_audio_input;
  struct AudioLimiter audio_limiter;
  struct PipeWireVideoData pipewire_video;
  struct PipeWireAudioCore audio_core;
  struct AudioSource audio_output;
  struct AudioSource audio_input;
  struct pw_main_loop *loop;
  struct spa_source *watchdog;
  pthread_mutex_t mux_mutex;
  AVFormatContext *ofmt_ctx;
  u64 modifier;
  enum AVPixelFormat capture_format;
  enum AVColorSpace color_space;
  enum AVColorRange color_range;
  _Atomic i64 video_first_ns;
  _Atomic i64 start_ns;
  _Atomic u64 watchdog_start_ns;
  _Atomic u32 negotiation_done;
  _Atomic u32 audio_active;
  _Atomic u32 failed;
  u32 audio_thread_loop_running;
  u32 printed_buffer;
  struct pw_buffer *pending_buffers[8];
  u32 pending_head;
  u32 pending_tail;
};

internal u32 has_vk_extension(const c8 *const *extensions, i32 count, const c8 *name) {
  for (i32 i = 0; i < count; i++) {
    if (extensions[i] != 0 && strcmp(extensions[i], name) == 0) {
      return 1;
    }
  }
  return 0;
}

internal u32 vulkan_drm_modifiers(AVBufferRef *device_ref, VkFormat format, u64 **out_modifiers) {
  *out_modifiers = 0;

  AVHWDeviceContext *device = (AVHWDeviceContext *)device_ref->data;
  AVVulkanDeviceContext *hwctx = (AVVulkanDeviceContext *)device->hwctx;
  expect(hwctx->get_proc_addr != 0, "Vulkan get_proc_addr");

  if (!has_vk_extension(hwctx->enabled_dev_extensions, hwctx->nb_enabled_dev_extensions, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) ||
      !has_vk_extension(hwctx->enabled_dev_extensions, hwctx->nb_enabled_dev_extensions, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) ||
      !has_vk_extension(hwctx->enabled_dev_extensions, hwctx->nb_enabled_dev_extensions, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) {
    fprintf(stderr, "Vulkan device is missing DMABUF import extensions\n");
    return 0;
  }

  PFN_vkGetPhysicalDeviceFormatProperties2 get_props = (PFN_vkGetPhysicalDeviceFormatProperties2)hwctx->get_proc_addr(hwctx->inst, "vkGetPhysicalDeviceFormatProperties2");
  expect(get_props != 0, "vkGetPhysicalDeviceFormatProperties2");

  VkDrmFormatModifierPropertiesListEXT properties_list = {
      .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
  };
  VkFormatProperties2 format_properties = {
      .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
      .pNext = &properties_list,
  };
  get_props(hwctx->phys_dev, format, &format_properties);
  if (properties_list.drmFormatModifierCount == 0) {
    fprintf(stderr, "Vulkan device exposes no DRM modifiers for the capture format\n");
    return 0;
  }

  VkDrmFormatModifierPropertiesEXT *properties = calloc(properties_list.drmFormatModifierCount, sizeof(*properties));
  expect(properties != 0);
  properties_list.pDrmFormatModifierProperties = properties;
  get_props(hwctx->phys_dev, format, &format_properties);

  u64 *modifiers = malloc(properties_list.drmFormatModifierCount * sizeof(*modifiers));
  expect(modifiers != 0);

  u32 num_modifiers = 0;
  // Prefer explicit tiled modifiers; linear is the fallback.
  for (u32 pass = 0; pass < 2; pass++) {
    for (u32 i = 0; i < properties_list.drmFormatModifierCount; i++) {
      u64 modifier = properties[i].drmFormatModifier;
      VkFormatFeatureFlags features = properties[i].drmFormatModifierTilingFeatures;

      if (modifier == DRM_FORMAT_MOD_INVALID || properties[i].drmFormatModifierPlaneCount != 1) {
        continue;
      }
      if ((modifier == DRM_FORMAT_MOD_LINEAR) != (pass == 1)) {
        continue;
      }
      if ((features & (VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)) != (VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)) {
        continue;
      }

      u32 duplicate = 0;
      for (u32 j = 0; j < num_modifiers; j++) {
        if (modifiers[j] == modifier) {
          duplicate = 1;
          break;
        }
      }
      if (!duplicate) {
        modifiers[num_modifiers++] = modifier;
      }
    }
  }

  free(properties);
  if (num_modifiers == 0) {
    free(modifiers);
    fprintf(stderr, "Vulkan device exposes no usable DRM modifier for the capture format\n");
    return 0;
  }

  *out_modifiers = modifiers;
  return num_modifiers;
}

internal enum AVColorSpace color_space_from_spa(enum spa_video_color_matrix matrix) {
  switch (matrix) {
  case SPA_VIDEO_COLOR_MATRIX_BT601:
    return AVCOL_SPC_SMPTE170M;
  case SPA_VIDEO_COLOR_MATRIX_BT709:
  default:
    return AVCOL_SPC_BT709;
  }
}

internal enum AVColorRange color_range_from_spa(enum spa_video_color_range range) {
  switch (range) {
  case SPA_VIDEO_COLOR_RANGE_16_235:
    return AVCOL_RANGE_MPEG;
  case SPA_VIDEO_COLOR_RANGE_0_255:
  default:
    return AVCOL_RANGE_JPEG;
  }
}

#define WAIT_FOR_BUS_PROCESS(bus, cond)                                                                                                                                                                \
  {                                                                                                                                                                                                    \
    while (1) {                                                                                                                                                                                        \
      while (sd_bus_process(bus, 0) != 0) {                                                                                                                                                            \
      }                                                                                                                                                                                                \
      if (cond) {                                                                                                                                                                                      \
        break;                                                                                                                                                                                         \
      }                                                                                                                                                                                                \
      sd_bus_wait(bus, 100000);                                                                                                                                                                        \
    }                                                                                                                                                                                                  \
  }

// static uint32_t get_property_uint32_t(sd_bus *bus, const char *member) {
//   int32_t r;
//   sd_bus_message *reply = 0;
//   uint32_t res = 0;
//   r = sd_bus_get_property(bus, DESTINATION, PATH, INTERFACE, member, 0, &reply, "u");
//   if (r < 0) {
//     log_error2(r, "Call failed for", member);
//   }
//   r = sd_bus_message_read_basic(reply, 'u', &res);
//   if (r < 0) {
//     log_error2(r, "Failed to read reply for", member);
//   }
//   sd_bus_message_unref(reply);
//   return res;
// }
//
internal void call_method_screen_cast(sd_bus *bus, const c8 *member, sd_bus_message **reply, const c8 *types, ...) {
  sd_bus_error error = SD_BUS_ERROR_NULL;
  i32 ret;
  va_list args;
  va_start(args);
  ret = sd_bus_call_methodv(bus, DESTINATION, PATH, INTERFACE, member, &error, reply, types, args);
  va_end(args);
  if (unlikely(ret < 0)) {
    fprintf(stderr, "Error at " __FILE_NAME__ ":" STRINGIFY(__LINE__) ", Call failed for %s, %s: %s\n", member, error.name, error.message);
  }
  sd_bus_error_free(&error);
}

struct State {
  volatile u64 pipewire_serial;
  volatile u32 pipewire_serial_received;
  volatile u32 start_finished;
  volatile u32 session_created;
  volatile u32 source_selected;
  volatile u32 restore_token_received;
  c8 session_handle[PATH_MAX_LENGTH];
  c8 restore_token[RESTORE_TOKEN_MAX_LENGTH];
};

internal const c8 *str_end(const c8 *begin) {
  while (*begin++) {
  }
  return begin - 2;
}

internal u32 streq_reverse(const c8 *end1, const c8 *end2, u32 n) {
  for (u32 i = 0; i < n; i++) {
    if ((*(end1 - i)) != (*(end2 - i))) {
      return 0;
    }
  }
  return 1;
}

// The restore token is a credential, so keep it in the cache directory with
// owner-only permissions.
internal void ensure_cache_directory(void) {
  c8 dir[PATH_MAX];
  u32 len = get_path_xdg_cache(dir);
  dir[len] = 0;
  if (mkdir(dir, S_IRWXU) == 0 || errno == EEXIST) {
    return;
  }
  if (errno != ENOENT) {
    fprintf(stderr, "Warning: could not create %s: %s\n", dir, strerror(errno));
    return;
  }

  // The cache root may not exist yet either.
  len -= sizeof(PROJECT_PATH_NAME) - 1;
  c8 root[PATH_MAX];
  memcpy(root, dir, len);
  root[len] = 0;
  if (mkdir(root, S_IRWXU) == -1 && errno != EEXIST) {
    fprintf(stderr, "Warning: could not create %s: %s\n", root, strerror(errno));
    return;
  }
  if (mkdir(dir, S_IRWXU) == -1 && errno != EEXIST) {
    fprintf(stderr, "Warning: could not create %s: %s\n", dir, strerror(errno));
  }
}

internal void load_restore_token(c8 *token, u32 capacity) {
  token[0] = 0;

  c8 path[PATH_MAX];
  get_file_path(cache, RESTORE_TOKEN_FILE, path);
  FILE *file = fopen(path, "r");
  if (file == 0) {
    return;
  }
  u32 len = (u32)fread(token, 1, capacity - 1, file);
  u32 truncated = len == capacity - 1 && fgetc(file) != EOF;
  fclose(file);
  token[len] = 0;
  if (truncated) {
    fprintf(stderr, "Warning: %s contains an oversized restore token, ignoring it\n", path);
    token[0] = 0;
    return;
  }

  while (len > 0 && (token[len - 1] == '\n' || token[len - 1] == '\r' || token[len - 1] == ' ')) {
    token[--len] = 0;
  }
}

internal void save_restore_token(const c8 *token) {
  if (token[0] == 0) {
    return;
  }

  ensure_cache_directory();
  c8 path[PATH_MAX];
  get_file_path(cache, RESTORE_TOKEN_FILE, path);
  i32 fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR);
  if (fd == -1) {
    fprintf(stderr, "Warning: could not open %s: %s\n", path, strerror(errno));
    return;
  }

  u32 len = strlen(token);
  u32 written = 0;
  while (written < len) {
    i64 ret = write(fd, token + written, len - written);
    if (ret == -1) {
      if (errno == EINTR) {
        continue;
      }
      fprintf(stderr, "Warning: could not write %s: %s\n", path, strerror(errno));
      break;
    }
    written += (u32)ret;
  }
  close(fd);
}

internal i32 request_handler(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)ret_error;
  struct State *state = (struct State *)userdata;
  i32 ret;
  u32 response;
  ret = sd_bus_message_read_basic(m, 'u', &response);
  if (response != 0) {
    // TODO: gracefuly cancel
    exit(1);
  }
  const c8 *path = sd_bus_message_get_path(m);
  const c8 *path_end = str_end(path);
  if (streq_reverse(path_end, str_end(CREATE_SESSION_TOKEN), sizeof(CREATE_SESSION_TOKEN) - 1)) {
    ret = sd_bus_message_enter_container(m, 'a', "{sv}");
    expect(ret >= 0);
    while ((ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
      const c8 *key;
      const c8 *value;
      sd_bus_message_read_basic(m, 's', &key);
      if (memcmp(key, "session_handle", sizeof("session_handle")) == 0) {
        sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, "s");
        sd_bus_message_read_basic(m, 's', &value);
        strncpy(state->session_handle, value, PATH_MAX_LENGTH);
        state->session_created = 1;
        ret = sd_bus_message_exit_container(m);
        expect(ret >= 0);
      }
      ret = sd_bus_message_exit_container(m);
      expect(ret >= 0);
    }
    ret = sd_bus_message_exit_container(m);
    expect(ret >= 0);
  } else if (streq_reverse(path_end, str_end(SELECT_SOURCES_TOKEN), sizeof(SELECT_SOURCES_TOKEN) - 1)) {
    state->source_selected = 1;
  } else if (streq_reverse(path_end, str_end(CAPTURE_STARTED_TOKEN), sizeof(CAPTURE_STARTED_TOKEN) - 1)) {
    ret = sd_bus_message_enter_container(m, 'a', "{sv}");
    expect(ret >= 0);
    while ((ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
      const c8 *key;
      ret = sd_bus_message_read_basic(m, 's', &key);
      expect(ret >= 0);
      const c8 *variant_signature;
      ret = sd_bus_message_peek_type(m, 0, &variant_signature);
      expect(ret >= 0);
      ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, variant_signature);
      expect(ret >= 0);
      if (memcmp(key, "streams", sizeof("streams")) == 0 && memcmp(variant_signature, "a(ua{sv})", sizeof("a(ua{sv})")) == 0) {
        ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "(ua{sv})");
        expect(ret >= 0);
        while ((ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_STRUCT, "ua{sv}")) > 0) {
          // Deprecated in version 6: targeting by node ID can misidentify a
          // reused ID. The pipewire-serial property below is authoritative.
          u32 node_id;
          ret = sd_bus_message_read_basic(m, 'u', &node_id);
          expect(ret >= 0);
          (void)node_id;
          ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
          expect(ret >= 0);
          while ((ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
            const c8 *stream_key;
            ret = sd_bus_message_read_basic(m, 's', &stream_key);
            expect(ret >= 0);
            const c8 *stream_signature;
            ret = sd_bus_message_peek_type(m, 0, &stream_signature);
            expect(ret >= 0);
            ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, stream_signature);
            expect(ret >= 0);
            if (memcmp(stream_key, "pipewire-serial", sizeof("pipewire-serial")) == 0 && memcmp(stream_signature, "t", sizeof("t")) == 0) {
              u64 serial;
              ret = sd_bus_message_read_basic(m, 't', &serial);
              expect(ret >= 0);
              state->pipewire_serial = serial;
              state->pipewire_serial_received = 1;
            } else {
              ret = sd_bus_message_skip(m, stream_signature);
              expect(ret >= 0);
            }
            ret = sd_bus_message_exit_container(m);
            expect(ret >= 0);
            ret = sd_bus_message_exit_container(m);
            expect(ret >= 0);
          }
          ret = sd_bus_message_exit_container(m);
          expect(ret >= 0);
          ret = sd_bus_message_exit_container(m);
          expect(ret >= 0);
        }
        ret = sd_bus_message_exit_container(m);
        expect(ret >= 0);
      } else if (memcmp(key, "restore_token", sizeof("restore_token")) == 0 && memcmp(variant_signature, "s", sizeof("s")) == 0) {
        const c8 *token;
        ret = sd_bus_message_read_basic(m, 's', &token);
        expect(ret >= 0);
        strncpy(state->restore_token, token, sizeof(state->restore_token) - 1);
        state->restore_token_received = 1;
      } else {
        ret = sd_bus_message_skip(m, variant_signature);
        expect(ret >= 0);
      }
      ret = sd_bus_message_exit_container(m);
      expect(ret >= 0);
      ret = sd_bus_message_exit_container(m);
      expect(ret >= 0);
    }
    ret = sd_bus_message_exit_container(m);
    expect(ret >= 0);
    state->start_finished = 1;
  } else {
    fprintf(stderr, "Error, unknown %s\n", path);
  }
  return 0;
}

internal void screen_cast_portal(struct PipeWireVideoData *info) {
  i32 ret;

  ret = sd_bus_default_user(&info->bus);
  expect(ret >= 0);

  // uint32_t cursor_modes = get_property_uint32_t(info->bus, "AvailableCursorModes");
  // assert((cursor_modes & 0x1) != 0);
  // uint32_t source_types = get_property_uint32_t(info->bus, "AvailableSourceTypes");
  // assert(source_types & 2);

  struct State state = {};
  c8 restore_token[RESTORE_TOKEN_MAX_LENGTH];
  load_restore_token(restore_token, sizeof(restore_token));

  ret = sd_bus_match_signal(info->bus, 0, 0, 0, "org.freedesktop.portal.Request", 0, request_handler, &state);
  expect(ret >= 0);
  ret = sd_bus_match_signal(info->bus, 0, 0, 0, "org.freedesktop.portal.Session", 0, request_handler, &state);
  expect(ret >= 0);

  call_method_screen_cast(info->bus, "CreateSession", 0, "a{sv}", 2, "handle_token", "s", CREATE_SESSION_TOKEN, "session_handle_token", "s", "capture_session_token");
  WAIT_FOR_BUS_PROCESS(info->bus, state.session_created);
  if (restore_token[0] != 0) {
    call_method_screen_cast(info->bus, "SelectSources", 0, "oa{sv}", state.session_handle, 6, "handle_token", "s", SELECT_SOURCES_TOKEN, "types", "u", 1, "multiple", "b", 0, "cursor_mode", "u", 2,
                            "persist_mode", "u", 2, "restore_token", "s", restore_token);
  } else {
    call_method_screen_cast(info->bus, "SelectSources", 0, "oa{sv}", state.session_handle, 5, "handle_token", "s", SELECT_SOURCES_TOKEN, "types", "u", 1, "multiple", "b", 0, "cursor_mode", "u", 2,
                            "persist_mode", "u", 2);
  }
  WAIT_FOR_BUS_PROCESS(info->bus, state.source_selected);
  call_method_screen_cast(info->bus, "Start", 0, "osa{sv}", state.session_handle, "", 1, "handle_token", "s", CAPTURE_STARTED_TOKEN);
  WAIT_FOR_BUS_PROCESS(info->bus, state.start_finished);
  // Restore tokens are single-use; the portal hands out the token for the next
  // run in the Start response.
  if (state.restore_token_received) {
    save_restore_token(state.restore_token);
  }
  expect(state.pipewire_serial_received, "portal did not provide pipewire-serial (requires ScreenCast version 6)");
  info->pipewire_serial = state.pipewire_serial;
  sd_bus_message *reply = 0;
  call_method_screen_cast(info->bus, "OpenPipeWireRemote", &reply, "oa{sv}", state.session_handle, 0);
  i32 fd;
  ret = sd_bus_message_read_basic(reply, 'h', &fd);
  expect(ret >= 0);
  // why??
  info->fd = dup(fd);
  expect(info->fd >= 0);
  // info->fd = fd;
  sd_bus_message_unref(reply);
}

internal void dbus_process(void *userdata, i32 fd, u32 mask) {
  (void)fd, (void)mask;
  struct PipeWireVideoData *info = (struct PipeWireVideoData *)userdata;
  while (sd_bus_process(info->bus, 0) != 0) {
  }
}

internal int do_quit(struct spa_loop *loop, bool async, uint32_t seq, const void *data, size_t size, void *user_data) {
  (void)loop, (void)async, (void)seq, (void)data, (void)size;
  struct Data *d = (struct Data *)user_data;
  pw_main_loop_quit(d->loop);
  return 0;
}

internal void fail_stream(struct Data *d, const c8 *message) {
  fprintf(stderr, "ERROR: %s\n", message);
  d->failed = 1;
  pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
}

internal void descriptor_buffer_free(void *opaque, u8 *data) {
  (void)opaque, (void)data;
}

// libplacebo's DRM_PRIME ARGB8888 import double-applies the BGRA sample order
// on Vulkan, so swap red and blue back on the GPU.
internal const c8 swap_red_blue_shader[] = "//!HOOK MAIN\n"
                                           "//!BIND HOOKED\n"
                                           "vec4 hook() { vec4 c = HOOKED_tex(HOOKED_pos); return c.bgra; }\n";

// libplacebo holds a frame until the next input arrives, so the PipeWire buffer
// must stay dequeued until the converted frame comes out of the filter.
internal void pending_push(struct Data *d, struct pw_buffer *b) {
  u32 next = (d->pending_tail + 1) % SPA_N_ELEMENTS(d->pending_buffers);
  expect(next != d->pending_head, "pending buffer queue overflow");
  d->pending_buffers[d->pending_tail] = b;
  d->pending_tail = next;
}

internal void pending_queue_one(struct Data *d) {
  if (d->pending_head == d->pending_tail) {
    return;
  }
  struct pw_buffer *b = d->pending_buffers[d->pending_head];
  d->pending_head = (d->pending_head + 1) % SPA_N_ELEMENTS(d->pending_buffers);
  pw_stream_queue_buffer(d->pipewire_video.stream, b);
}

internal void pending_queue_all(struct Data *d) {
  while (d->pending_head != d->pending_tail) {
    pending_queue_one(d);
  }
}

internal void on_error(void *userdata, u32 id, i32 seq, i32 res, const c8 *message) {
  struct Data *d = (struct Data *)userdata;
  fprintf(stderr, "ERROR: %d, %d, %d, %s\n", id, seq, res, message);
  d->failed = 1;
  pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
}

internal const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_error,
};

internal void init_vulkan_device(struct FFmpegVideoData *data) {
  i32 ret = av_hwdevice_ctx_create(&data->device_ref, AV_HWDEVICE_TYPE_VULKAN, NULL, NULL, 0);
  expect(ret == 0, "av_hwdevice_ctx_create(Vulkan)");
}

internal void init_filter_graph(struct FFmpegVideoData *data, u32 width, u32 height, enum AVColorSpace color_space, enum AVColorRange color_range) {
  const AVFilter *buffersrc = avfilter_get_by_name("buffer");
  const AVFilter *convert = avfilter_get_by_name("libplacebo");
  const AVFilter *buffersink = avfilter_get_by_name("buffersink");
  expect(buffersrc != 0 && convert != 0 && buffersink != 0, "avfilter_get_by_name");

  data->filter_graph = avfilter_graph_alloc();
  expect(data->filter_graph != 0);

  data->buffersrc_ctx = avfilter_graph_alloc_filter(data->filter_graph, buffersrc, "in");
  expect(data->buffersrc_ctx != 0, "avfilter_graph_alloc_filter(buffer)");

  AVBufferSrcParameters *params = av_buffersrc_parameters_alloc();
  expect(params != 0);
  params->format = AV_PIX_FMT_DRM_PRIME;
  params->width = (i32)width;
  params->height = (i32)height;
  params->time_base = data->time_base;
  params->frame_rate = av_inv_q(data->time_base);
  params->color_space = color_space;
  params->color_range = color_range;
  params->chroma_location = AVCHROMA_LOC_CENTER;
  params->hw_frames_ctx = data->src_frames_ref;
  i32 ret = av_buffersrc_parameters_set(data->buffersrc_ctx, params);
  av_free(params);
  expect(ret >= 0, "av_buffersrc_parameters_set");

  ret = avfilter_init_dict(data->buffersrc_ctx, 0);
  expect(ret >= 0, "avfilter_init_dict(buffer)");

  // libplacebo imports the DRM PRIME frame directly from its fourcc/modifier
  // and converts it to NV12 on the GPU. This avoids FFmpeg's DRM->Vulkan path,
  // which creates an R8G8B8A8 image for sw_format=BGRA and swaps red/blue.
  data->convert_ctx = avfilter_graph_alloc_filter(data->filter_graph, convert, "convert");
  expect(data->convert_ctx != 0, "avfilter_graph_alloc_filter(libplacebo)");
  data->convert_ctx->hw_device_ctx = av_buffer_ref(data->device_ref);
  expect(data->convert_ctx->hw_device_ctx != 0);
  ret = av_opt_set_bin(data->convert_ctx->priv, "custom_shader_bin", (const u8 *)swap_red_blue_shader, sizeof(swap_red_blue_shader) - 1, 0);
  expect(ret >= 0, "av_opt_set_bin(custom_shader_bin)");
  ret = avfilter_init_str(data->convert_ctx, "format=nv12:range=limited");
  expect(ret >= 0, "avfilter_init_str(libplacebo)");

  ret = avfilter_graph_create_filter(&data->buffersink_ctx, buffersink, "out", "pixel_formats=vulkan", 0, data->filter_graph);
  expect(ret >= 0, "avfilter_graph_create_filter(buffersink)");

  ret = avfilter_link(data->buffersrc_ctx, 0, data->convert_ctx, 0);
  expect(ret >= 0, "avfilter_link");
  ret = avfilter_link(data->convert_ctx, 0, data->buffersink_ctx, 0);
  expect(ret >= 0, "avfilter_link");

  ret = avfilter_graph_config(data->filter_graph, 0);
  expect(ret >= 0, "avfilter_graph_config");
}

internal void init_ffmpeg_video(struct FFmpegVideoData *data, u32 width, u32 height, enum AVPixelFormat capture_format, enum AVColorSpace color_space, enum AVColorRange color_range) {
  const AVCodec *codec = avcodec_find_encoder_by_name("av1_vulkan");
  expect(codec != 0, "avcodec_find_encoder_by_name");
  data->avctx = avcodec_alloc_context3(codec);
  expect(data->avctx != 0, "avcodec_alloc_context3");

  data->avctx->width = (i32)width;
  data->avctx->height = (i32)height;
  data->avctx->time_base = data->time_base;
  data->avctx->pix_fmt = AV_PIX_FMT_VULKAN;
  data->avctx->bit_rate = 10'000'000;
  data->avctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

  data->frames_ref = av_hwframe_ctx_alloc(data->device_ref);
  expect(data->frames_ref != 0);
  AVHWFramesContext *fc = (AVHWFramesContext *)data->frames_ref->data;
  expect(fc != 0);
  fc->format = AV_PIX_FMT_VULKAN;
  fc->sw_format = AV_PIX_FMT_NV12;
  fc->width = (i32)width;
  fc->height = (i32)height;
  fc->initial_pool_size = 20;
  i32 ret = av_hwframe_ctx_init(data->frames_ref);
  expect(ret == 0);

  // Frames context carrying the negotiated capture metadata (size/sw_format)
  // for libplacebo's DRM_PRIME import. No frames are allocated from it.
  data->src_frames_ref = av_hwframe_ctx_alloc(data->device_ref);
  expect(data->src_frames_ref != 0);
  AVHWFramesContext *src_fc = (AVHWFramesContext *)data->src_frames_ref->data;
  expect(src_fc != 0);
  src_fc->format = AV_PIX_FMT_VULKAN;
  src_fc->sw_format = capture_format;
  src_fc->width = (i32)width;
  src_fc->height = (i32)height;
  src_fc->initial_pool_size = 0;
  ret = av_hwframe_ctx_init(data->src_frames_ref);
  expect(ret == 0);

  data->avctx->hw_frames_ctx = av_buffer_ref(data->frames_ref);
  expect(data->avctx->hw_frames_ctx != 0);
  data->avctx->hw_device_ctx = av_buffer_ref(data->device_ref);
  expect(data->avctx->hw_device_ctx != 0);

  // av_opt_set_int(data->avctx->priv_data, "qp", 30, 0);
  // av_opt_set_int(data->avctx->priv_data, "quality", 5, 0);

  ret = avcodec_open2(data->avctx, codec, NULL);
  expect(ret == 0);

  data->drm_frame = av_frame_alloc();
  expect(data->drm_frame != 0);
  data->nv12_frame = av_frame_alloc();
  expect(data->nv12_frame != 0);
  data->pkt = av_packet_alloc();
  expect(data->pkt != 0);

  // The filter graph writes NV12 on the GPU. Its output frames get
  // VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR from av_hwframe_ctx_init(), so the
  // encoder can consume them without another copy.
  init_filter_graph(data, width, height, color_space, color_range);
}

// Both streams share one muxer so timestamps are interleaved and A/V stays in a
// single output.mkv. Codec time bases feed the muxer directly; it rescales to
// the container time base.
internal void write_packet(struct Data *d, AVCodecContext *avctx, AVStream *out_stream, AVPacket *pkt) {
  av_packet_rescale_ts(pkt, avctx->time_base, out_stream->time_base);

  pkt->stream_index = out_stream->index;

  pthread_mutex_lock(&d->mux_mutex);
  i32 ret = av_interleaved_write_frame(d->ofmt_ctx, pkt);
  pthread_mutex_unlock(&d->mux_mutex);
  if (unlikely(ret < 0)) {
    fprintf(stderr, "ERROR: av_interleaved_write_frame: %s (pts=%ld dts=%ld duration=%ld flags=0x%x size=%d)\n", av_err2str(ret), (long)pkt->pts, (long)pkt->dts, (long)pkt->duration, pkt->flags,
            pkt->size);
  }
  expect(ret >= 0);

  av_packet_unref(pkt);
}

internal void add_output_stream(struct Data *d, AVCodecContext *avctx, AVStream **out_stream, const c8 *title, u32 is_default) {
  AVStream *st = avformat_new_stream(d->ofmt_ctx, 0);
  expect(st != 0);

  i32 ret = avcodec_parameters_from_context(st->codecpar, avctx);
  expect(ret >= 0);

  st->codecpar->codec_tag = 0;
  st->time_base = avctx->time_base;

  if (title != 0) {
    av_dict_set(&st->metadata, "title", title, 0);
  }
  if (is_default) {
    st->disposition = AV_DISPOSITION_DEFAULT;
  }

  *out_stream = st;
}

internal void init_output(struct Data *d) {
  i32 ret = avformat_alloc_output_context2(&d->ofmt_ctx, 0, 0, "output.mkv");
  expect(ret >= 0);
  expect(d->ofmt_ctx);

  add_output_stream(d, d->ffmpeg_video.avctx, &d->ffmpeg_video.out_stream, 0, 0);
  add_output_stream(d, d->ffmpeg_audio_mixed.avctx, &d->ffmpeg_audio_mixed.out_stream, "Mixed", 1);
  add_output_stream(d, d->ffmpeg_audio_output.avctx, &d->ffmpeg_audio_output.out_stream, "Output", 0);
  add_output_stream(d, d->ffmpeg_audio_input.avctx, &d->ffmpeg_audio_input.out_stream, "Input", 0);

  if (!(d->ofmt_ctx->oformat->flags & AVFMT_NOFILE)) {
    ret = avio_open(&d->ofmt_ctx->pb, "output.mkv", AVIO_FLAG_WRITE);
    expect(ret >= 0);
  }

  ret = avformat_write_header(d->ofmt_ctx, 0);
  expect(ret >= 0);
}

internal void finish_output(struct Data *d) {
  if (d->ofmt_ctx == 0) {
    return;
  }

  av_write_trailer(d->ofmt_ctx);
  if (!(d->ofmt_ctx->oformat->flags & AVFMT_NOFILE)) {
    avio_closep(&d->ofmt_ctx->pb);
  }

  avformat_free_context(d->ofmt_ctx);
  d->ofmt_ctx = 0;
}

internal void write_video_packet(struct Data *d) {
  struct FFmpegVideoData *ff = &d->ffmpeg_video;
  write_packet(d, ff->avctx, ff->out_stream, ff->pkt);
}

internal void write_audio_packet(struct Data *d, struct FFmpegAudioData *ff) {
  write_packet(d, ff->avctx, ff->out_stream, ff->pkt);
}

internal void drain_audio_packets(struct Data *d, struct FFmpegAudioData *ff) {
  while (1) {
    i32 ret = avcodec_receive_packet(ff->avctx, ff->pkt);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
      return;
    }
    expect(ret == 0, "avcodec_receive_packet");
    write_audio_packet(d, ff);
  }
}

internal void send_audio_frame(struct Data *d, struct FFmpegAudioData *ff, AVFrame *frame) {
  i32 ret;
  while ((ret = avcodec_send_frame(ff->avctx, frame)) == AVERROR(EAGAIN)) {
    drain_audio_packets(d, ff);
  }
  expect(ret == 0, "avcodec_send_frame");
  drain_audio_packets(d, ff);
}

// Keep enough room for one PipeWire chunk plus the sub-frame remainder left by
// the encoder. Grows only if the quantum is unexpectedly large.
internal void audio_fifo_reserve(struct FFmpegAudioData *ff, u32 n_frames) {
  if (ff->fifo_start + ff->fifo_length + n_frames <= ff->fifo_capacity) {
    return;
  }

  if (ff->fifo_start != 0) {
    if (ff->fifo_length != 0) {
      memmove(ff->fifo, ff->fifo + (size_t)ff->fifo_start * AUDIO_CHANNELS, (size_t)ff->fifo_length * AUDIO_FRAME_BYTES);
    }
    ff->fifo_start = 0;
    if (ff->fifo_length + n_frames <= ff->fifo_capacity) {
      return;
    }
  }

  u32 capacity = ff->fifo_capacity != 0 ? ff->fifo_capacity : 2048;
  while (capacity < ff->fifo_length + n_frames) {
    capacity <<= 1;
  }

  ff->fifo = realloc(ff->fifo, (size_t)capacity * AUDIO_FRAME_BYTES);
  expect(ff->fifo != 0, "realloc(audio fifo)");
  ff->fifo_capacity = capacity;
}

internal void audio_fifo_append(struct FFmpegAudioData *ff, const f32 *samples, u32 n_frames) {
  audio_fifo_reserve(ff, n_frames);
  memcpy(ff->fifo + (size_t)(ff->fifo_start + ff->fifo_length) * AUDIO_CHANNELS, samples, (size_t)n_frames * AUDIO_FRAME_BYTES);
  ff->fifo_length += n_frames;
}

// Encode exactly one frame from the front of the FIFO without consuming it, so
// the same samples can also feed the mix.
internal void audio_send_front_frame(struct Data *d, struct FFmpegAudioData *ff) {
  i32 frame_size = ff->avctx->frame_size;
  i32 ret = av_frame_make_writable(ff->frame);
  expect(ret == 0, "av_frame_make_writable");

  memcpy(ff->frame->data[0], ff->fifo + (size_t)ff->fifo_start * AUDIO_CHANNELS, (size_t)frame_size * AUDIO_FRAME_BYTES);
  ff->frame->nb_samples = frame_size;
  ff->frame->pts = ff->pts_base + (i64)ff->samples_sent;
  send_audio_frame(d, ff, ff->frame);
  ff->samples_sent += (u32)frame_size;
}

internal void encode_audio_from_fifo(struct Data *d, struct FFmpegAudioData *ff) {
  i32 frame_size = ff->avctx->frame_size;
  expect(frame_size > 0, "opus frame_size");

  while (ff->fifo_length >= (u32)frame_size) {
    audio_send_front_frame(d, ff);
    ff->fifo_start += (u32)frame_size;
    ff->fifo_length -= (u32)frame_size;
  }
}

internal void flush_audio(struct Data *d, struct FFmpegAudioData *ff) {
  if (ff->avctx == 0) {
    return;
  }

  i32 frame_size = ff->avctx->frame_size;
  expect(frame_size > 0, "opus frame_size");

  // A source that stalled can leave whole frames buffered; don't drop them.
  encode_audio_from_fifo(d, ff);

  // libopus can end on a partial frame; it zero-pads internally and marks the
  // padding as discard padding, so the tail is not counted as real audio.
  if (ff->started != 0 && ff->fifo_length != 0 && ff->fifo_length < (u32)frame_size) {
    i32 ret = av_frame_make_writable(ff->frame);
    expect(ret >= 0, "av_frame_make_writable");

    u32 n = ff->fifo_length;
    size_t bytes = (size_t)n * AUDIO_FRAME_BYTES;
    memcpy(ff->frame->data[0], ff->fifo + (size_t)ff->fifo_start * AUDIO_CHANNELS, bytes);
    memset((u8 *)ff->frame->data[0] + bytes, 0, (size_t)((u32)frame_size - n) * AUDIO_FRAME_BYTES);
    ff->frame->nb_samples = (i32)n;
    ff->frame->pts = ff->pts_base + (i64)ff->samples_sent;
    send_audio_frame(d, ff, ff->frame);

    ff->fifo_start += n;
    ff->fifo_length = 0;
    ff->samples_sent += n;
  }

  send_audio_frame(d, ff, 0);
}

// The mixed track goes through alimiter before Opus. alimiter works in double,
// so feed it doubles directly instead of making the graph convert twice.
internal void init_audio_limiter(struct AudioLimiter *lim, i32 frame_size) {
  lim->graph = avfilter_graph_alloc();
  expect(lim->graph != 0);

  const AVFilter *buffersrc = avfilter_get_by_name("abuffer");
  const AVFilter *limiter = avfilter_get_by_name("alimiter");
  const AVFilter *buffersink = avfilter_get_by_name("abuffersink");
  expect(buffersrc != 0 && limiter != 0 && buffersink != 0, "audio filter lookup");

  lim->buffersrc_ctx = avfilter_graph_alloc_filter(lim->graph, buffersrc, "in");
  expect(lim->buffersrc_ctx != 0, "avfilter_graph_alloc_filter(abuffer)");

  AVBufferSrcParameters *params = av_buffersrc_parameters_alloc();
  expect(params != 0);
  params->format = AV_SAMPLE_FMT_DBL;
  params->sample_rate = AUDIO_SAMPLE_RATE;
  params->time_base = (AVRational){1, AUDIO_SAMPLE_RATE};
  av_channel_layout_default(&params->ch_layout, AUDIO_CHANNELS);
  i32 ret = av_buffersrc_parameters_set(lim->buffersrc_ctx, params);
  av_channel_layout_uninit(&params->ch_layout);
  av_free(params);
  expect(ret >= 0, "av_buffersrc_parameters_set(abuffer)");

  ret = avfilter_init_dict(lim->buffersrc_ctx, 0);
  expect(ret >= 0, "avfilter_init_dict(abuffer)");

  AVFilterContext *limiter_ctx = avfilter_graph_alloc_filter(lim->graph, limiter, "limit");
  expect(limiter_ctx != 0, "avfilter_graph_alloc_filter(alimiter)");
  ret = av_opt_set(limiter_ctx->priv, "latency", "1", 0);
  expect(ret >= 0, "av_opt_set(alimiter)");
  ret = avfilter_init_str(limiter_ctx, 0);
  expect(ret >= 0, "avfilter_init_str(alimiter)");

  ret = avfilter_graph_create_filter(&lim->buffersink_ctx, buffersink, "out", "sample_formats=flt:samplerates=48000:channel_layouts=stereo", 0, lim->graph);
  expect(ret >= 0, "avfilter_graph_create_filter(abuffersink)");

  ret = avfilter_link(lim->buffersrc_ctx, 0, limiter_ctx, 0);
  expect(ret >= 0, "avfilter_link");
  ret = avfilter_link(limiter_ctx, 0, lim->buffersink_ctx, 0);
  expect(ret >= 0, "avfilter_link");
  ret = avfilter_graph_config(lim->graph, 0);
  expect(ret >= 0, "avfilter_graph_config(audio)");

  lim->in_frame = av_frame_alloc();
  lim->out_frame = av_frame_alloc();
  expect(lim->in_frame != 0 && lim->out_frame != 0);

  lim->in_frame->format = AV_SAMPLE_FMT_DBL;
  lim->in_frame->sample_rate = AUDIO_SAMPLE_RATE;
  av_channel_layout_default(&lim->in_frame->ch_layout, AUDIO_CHANNELS);
  lim->in_frame->nb_samples = frame_size;
  ret = av_frame_get_buffer(lim->in_frame, 0);
  expect(ret >= 0);

  lim->samples_in = 0;
}

internal void audio_limiter_drain(struct Data *d) {
  struct AudioLimiter *lim = &d->audio_limiter;
  struct FFmpegAudioData *mixed = &d->ffmpeg_audio_mixed;

  while (1) {
    i32 ret = av_buffersink_get_frame(lim->buffersink_ctx, lim->out_frame);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
      break;
    }
    expect(ret >= 0, "av_buffersink_get_frame");
    audio_fifo_append(mixed, (const f32 *)lim->out_frame->data[0], (u32)lim->out_frame->nb_samples);
    av_frame_unref(lim->out_frame);
  }

  encode_audio_from_fifo(d, mixed);
}

internal void audio_limiter_feed_frame(struct Data *d, const f32 *output, const f32 *input, u32 n_frames) {
  struct AudioLimiter *lim = &d->audio_limiter;

  i32 ret = av_frame_make_writable(lim->in_frame);
  expect(ret >= 0, "av_frame_make_writable(limiter)");

  double *dst = (double *)lim->in_frame->data[0];
  u32 count = n_frames * AUDIO_CHANNELS;
  for (u32 i = 0; i < count; i++) {
    dst[i] = (double)output[i] + (double)input[i] * (double)TARGET_INPUT_NODE_VOLUME;
  }

  lim->in_frame->nb_samples = (i32)n_frames;
  lim->in_frame->pts = (i64)lim->samples_in;
  lim->samples_in += n_frames;

  ret = av_buffersrc_add_frame_flags(lim->buffersrc_ctx, lim->in_frame, AV_BUFFERSRC_FLAG_KEEP_REF);
  expect(ret >= 0, "av_buffersrc_add_frame_flags(limiter)");

  audio_limiter_drain(d);
}

internal void flush_audio_limiter(struct Data *d) {
  struct AudioLimiter *lim = &d->audio_limiter;
  if (lim->graph == 0) {
    return;
  }

  i32 ret = av_buffersrc_add_frame_flags(lim->buffersrc_ctx, 0, 0);
  expect(ret >= 0, "av_buffersrc_add_frame_flags(NULL)");
  audio_limiter_drain(d);
}

// End the mix on the same sample as the shorter stem: push the remaining
// common samples through the limiter, then drain it. The source FIFOs are left
// untouched so each stem's own flush still includes its tail.
internal void flush_mixed_audio(struct Data *d) {
  if (d->start_ns != -1 && d->audio_output.aligned != 0 && d->audio_input.aligned != 0) {
    struct FFmpegAudioData *output = &d->ffmpeg_audio_output;
    struct FFmpegAudioData *input = &d->ffmpeg_audio_input;
    u32 n = output->fifo_length;
    if (input->fifo_length < n) {
      n = input->fifo_length;
    }
    if (n != 0) {
      audio_limiter_feed_frame(d, output->fifo + (size_t)output->fifo_start * AUDIO_CHANNELS, input->fifo + (size_t)input->fifo_start * AUDIO_CHANNELS, n);
    }
  }

  flush_audio_limiter(d);
  flush_audio(d, &d->ffmpeg_audio_mixed);
}

// Drop everything before the common start so this source's sample 0 and the
// mixed/stem timeline start at the same instant.
internal void audio_source_trim(struct AudioSource *src) {
  struct Data *d = src->d;
  struct FFmpegAudioData *ff = src->stem;

  i64 delta = atomic_load(&d->start_ns) - atomic_load(&src->first_ns);
  u64 drop = 0;
  if (delta > 0) {
    drop = (u64)av_rescale_q(delta, (AVRational){1, SPA_NSEC_PER_SEC}, (AVRational){1, AUDIO_SAMPLE_RATE});
  }

  if (drop >= ff->fifo_length) {
    src->pending_drop = drop - ff->fifo_length;
    ff->fifo_start = 0;
    ff->fifo_length = 0;
  } else {
    ff->fifo_start += (u32)drop;
    ff->fifo_length -= (u32)drop;
    src->pending_drop = 0;
  }

  src->aligned = 1;
  ff->started = 1;
  ff->pts_base = 0;
}

internal void maybe_set_start(struct Data *d) {
  if (atomic_load(&d->start_ns) != -1) {
    return;
  }

  i64 video = atomic_load(&d->video_first_ns);
  i64 output = atomic_load(&d->audio_output.first_ns);
  i64 input = atomic_load(&d->audio_input.first_ns);
  if (video == -1 || output == -1 || input == -1) {
    return;
  }

  i64 start = video;
  if (output > start) {
    start = output;
  }
  if (input > start) {
    start = input;
  }

  // Both audio callbacks run on the audio thread, so the trim below is only
  // safe when this function is called from that thread (never the video path).
  i64 expected = -1;
  if (!atomic_compare_exchange_strong(&d->start_ns, &expected, start)) {
    return;
  }

  audio_source_trim(&d->audio_output);
  audio_source_trim(&d->audio_input);

  d->ffmpeg_audio_mixed.started = 1;
  d->ffmpeg_audio_mixed.pts_base = 0;
}

// Produce output stem, input stem and mixed frame in lockstep so all three
// timelines consume the same samples. If either source is short, wait.
internal void audio_pump(struct Data *d) {
  if (d->start_ns == -1 || d->audio_output.aligned == 0 || d->audio_input.aligned == 0) {
    return;
  }

  i32 frame_size = d->ffmpeg_audio_mixed.avctx->frame_size;
  expect(frame_size > 0, "opus frame_size");

  struct FFmpegAudioData *output = &d->ffmpeg_audio_output;
  struct FFmpegAudioData *input = &d->ffmpeg_audio_input;

  while (output->fifo_length >= (u32)frame_size && input->fifo_length >= (u32)frame_size) {
    audio_send_front_frame(d, output);
    audio_send_front_frame(d, input);

    const f32 *output_samples = output->fifo + (size_t)output->fifo_start * AUDIO_CHANNELS;
    const f32 *input_samples = input->fifo + (size_t)input->fifo_start * AUDIO_CHANNELS;
    audio_limiter_feed_frame(d, output_samples, input_samples, (u32)frame_size);

    output->fifo_start += (u32)frame_size;
    output->fifo_length -= (u32)frame_size;
    input->fifo_start += (u32)frame_size;
    input->fifo_length -= (u32)frame_size;
  }
}

internal void audio_source_append(struct AudioSource *src, const u8 *data, u32 n_frames, i64 buffer_ns) {
  struct Data *d = src->d;
  struct FFmpegAudioData *ff = src->stem;

  atomic_store(&src->last_delivery_ns, monotonic_ns());

  if (src->seen == 0) {
    src->seen = 1;
    atomic_store(&src->first_ns, buffer_ns);
  }

  if (src->aligned != 0 && src->pending_drop != 0) {
    u32 skip = src->pending_drop > n_frames ? n_frames : (u32)src->pending_drop;
    src->pending_drop -= skip;
    data += (size_t)skip * AUDIO_FRAME_BYTES;
    n_frames -= skip;
    if (n_frames == 0) {
      return;
    }
  }

  audio_fifo_append(ff, (const f32 *)data, n_frames);

  if (src->aligned == 0) {
    maybe_set_start(d);
  }
  if (atomic_load(&d->start_ns) != -1 && src->aligned != 0) {
    audio_pump(d);
  }
}

internal void maybe_finish_negotiation(struct Data *d) {
  if (atomic_load(&d->negotiation_done) != 0) {
    return;
  }
  if (atomic_load(&d->pipewire_video.format_negotiated) == 0 || atomic_load(&d->audio_output.pw.rate) == 0 || atomic_load(&d->audio_input.pw.rate) == 0) {
    return;
  }

  atomic_store(&d->watchdog_start_ns, monotonic_ns());
  if (atomic_exchange(&d->negotiation_done, 1) == 0) {
    pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
  }
}

internal void on_param_changed_video(void *userdata, u32 id, const struct spa_pod *param) {
  struct Data *d = userdata;

  if (param == 0 || id != SPA_PARAM_Format) {
    return;
  }

  i32 ret = spa_format_parse(param, &d->pipewire_video.format.media_type, &d->pipewire_video.format.media_subtype);
  if (ret < 0) {
    return;
  }

  if (d->pipewire_video.format.media_type != SPA_MEDIA_TYPE_video || d->pipewire_video.format.media_subtype != SPA_MEDIA_SUBTYPE_raw) {
    return;
  }

  ret = spa_format_video_raw_parse(param, &d->pipewire_video.format.info.raw);
  if (ret < 0) {
    return;
  }

  printf("got video format:\n");
  printf("  format: %d (%s)\n", d->pipewire_video.format.info.raw.format, spa_debug_type_find_name(spa_type_video_format, d->pipewire_video.format.info.raw.format));
  printf("  size: %dx%d\n", d->pipewire_video.format.info.raw.size.width, d->pipewire_video.format.info.raw.size.height);
  printf("  framerate: %d/%d\n", d->pipewire_video.format.info.raw.framerate.num, d->pipewire_video.format.info.raw.framerate.denom);
  printf("  modifier: 0x%lx\n", (u64)d->pipewire_video.format.info.raw.modifier);

  if (spa_pod_find_prop(param, NULL, SPA_FORMAT_VIDEO_modifier) == 0) {
    fail_stream(d, "no DRM modifier negotiated: compositor only offered CPU memory; refusing to fall back");
    return;
  }
  if ((d->pipewire_video.format.info.raw.flags & SPA_VIDEO_FLAG_MODIFIER_FIXATION_REQUIRED) != 0) {
    // The producer announces the modifier list first and fixates it in a
    // second param_changed after it has test-allocated a buffer.
    puts("waiting for fixated DRM modifier");
    return;
  }
  if (d->pipewire_video.format.info.raw.modifier == DRM_FORMAT_MOD_INVALID) {
    fail_stream(d, "DRM modifier is invalid");
    return;
  }

  enum AVPixelFormat capture_format;
  switch (d->pipewire_video.format.info.raw.format) {
  case SPA_VIDEO_FORMAT_BGRA:
    capture_format = AV_PIX_FMT_BGRA;
    break;
  default:
    fprintf(stderr, "ERROR: unsupported DMABUF format %s, expected BGRA\n", spa_debug_type_find_name(spa_type_video_format, d->pipewire_video.format.info.raw.format));
    fail_stream(d, "unsupported DMABUF pixel format");
    return;
  }

  u32 width = d->pipewire_video.format.info.raw.size.width;
  u32 height = d->pipewire_video.format.info.raw.size.height;
  u64 modifier = d->pipewire_video.format.info.raw.modifier;

  if (d->pipewire_video.format_negotiated) {
    if (width != d->pipewire_video.width || height != d->pipewire_video.height || modifier != d->modifier || capture_format != d->capture_format) {
      fail_stream(d, "stream format changed after startup");
    }
    return;
  }

  d->pipewire_video.width = width;
  d->pipewire_video.height = height;
  d->modifier = modifier;
  d->capture_format = capture_format;
  d->color_space = color_space_from_spa(d->pipewire_video.format.info.raw.color_matrix);
  d->color_range = color_range_from_spa(d->pipewire_video.format.info.raw.color_range);

  u8 buffer[256];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
  const struct spa_pod *params[1];
  params[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_DmaBuf));
  ret = pw_stream_update_params(d->pipewire_video.stream, params, 1);
  expect(ret == 0, "pw_stream_update_params");

  d->pipewire_video.format_negotiated = 1;
  puts("format fixated, requesting DMABUF buffers");
  maybe_finish_negotiation(d);
}

internal void on_process_video(void *userdata) {
  struct Data *d = userdata;
  struct pw_buffer *b;
  struct spa_buffer *buf;

  b = pw_stream_dequeue_buffer(d->pipewire_video.stream);
  if (unlikely(b == 0)) {
    pw_log_warn("out of buffers: %m");
    return;
  }

  if (unlikely(d->ffmpeg_video.avctx == 0)) {
    pw_stream_queue_buffer(d->pipewire_video.stream, b);
    return;
  }

  buf = b->buffer;

  struct spa_meta_header *h = spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*h));
  if (unlikely(h == 0)) {
    fail_stream(d, "video buffer is missing SPA_META_Header");
    pw_stream_queue_buffer(d->pipewire_video.stream, b);
    return;
  }

  if (atomic_load(&d->video_first_ns) == -1) {
    atomic_store(&d->video_first_ns, h->pts);
  }
  // The start gate is completed by the audio thread (it owns the source
  // buffers); this path only waits for it.
  i64 start = atomic_load(&d->start_ns);
  if (start == -1 || h->pts < start) {
    pw_stream_queue_buffer(d->pipewire_video.stream, b);
    return;
  }
  i64 pts = (h->pts - start) / 6945795;

  u32 planes = 0;
  while (planes < buf->n_datas && buf->datas[planes].type == SPA_DATA_DmaBuf) {
    planes++;
  }
  if (unlikely(planes != 1)) {
    fail_stream(d, "unexpected DMABUF plane count for BGRA/BGRx");
    pw_stream_queue_buffer(d->pipewire_video.stream, b);
    return;
  }

  if (unlikely(d->printed_buffer == 0)) {
    printf("DMABUF: planes=%u fd=%ld stride=%d offset=%u\n", planes, buf->datas[0].fd, buf->datas[0].chunk->stride, buf->datas[0].chunk->offset);
    d->printed_buffer = 1;
  }

  struct FFmpegVideoData *ff = &d->ffmpeg_video;
  memset(&ff->drm_desc, 0, sizeof(ff->drm_desc));
  ff->drm_desc.nb_objects = (i32)planes;
  ff->drm_desc.nb_layers = 1;
  ff->drm_desc.layers[0].format = DRM_FORMAT_ARGB8888;
  ff->drm_desc.layers[0].nb_planes = (i32)planes;

  for (u32 i = 0; i < planes; i++) {
    struct spa_data *sd = &buf->datas[i];
    off_t object_size = lseek((i32)sd->fd, 0, SEEK_END);
    if (object_size < 0) {
      object_size = (off_t)sd->chunk->stride * (off_t)d->pipewire_video.height;
    }
    ff->drm_desc.objects[i].fd = (i32)sd->fd;
    ff->drm_desc.objects[i].size = (size_t)object_size;
    ff->drm_desc.objects[i].format_modifier = d->modifier;
    ff->drm_desc.layers[0].planes[i].object_index = (i32)i;
    ff->drm_desc.layers[0].planes[i].offset = (ptrdiff_t)sd->chunk->offset;
    ff->drm_desc.layers[0].planes[i].pitch = (ptrdiff_t)sd->chunk->stride;
  }

  av_frame_unref(ff->drm_frame);
  ff->drm_frame->format = AV_PIX_FMT_DRM_PRIME;
  ff->drm_frame->width = (i32)d->pipewire_video.width;
  ff->drm_frame->height = (i32)d->pipewire_video.height;
  ff->drm_frame->pts = pts;
  ff->drm_frame->colorspace = d->color_space;
  ff->drm_frame->color_range = d->color_range;
  ff->drm_frame->chroma_location = AVCHROMA_LOC_CENTER;
  ff->drm_frame->data[0] = (u8 *)&ff->drm_desc;
  ff->drm_frame->buf[0] = av_buffer_create((u8 *)&ff->drm_desc, sizeof(ff->drm_desc), descriptor_buffer_free, 0, 0);
  expect(ff->drm_frame->buf[0] != 0);
  ff->drm_frame->hw_frames_ctx = av_buffer_ref(ff->src_frames_ref);
  expect(ff->drm_frame->hw_frames_ctx != 0);

  i32 ret = av_buffersrc_add_frame_flags(ff->buffersrc_ctx, ff->drm_frame, AV_BUFFERSRC_FLAG_KEEP_REF);
  av_frame_unref(ff->drm_frame);
  if (unlikely(ret < 0)) {
    fprintf(stderr, "ERROR: av_buffersrc_add_frame_flags: %s\n", av_err2str(ret));
    pw_stream_queue_buffer(d->pipewire_video.stream, b);
    return;
  }
  pending_push(d, b);

  while (1) {
    ret = av_buffersink_get_frame(ff->buffersink_ctx, ff->nv12_frame);
    if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
      break;
    }
    if (unlikely(ret < 0)) {
      fprintf(stderr, "ERROR: av_buffersink_get_frame: %s\n", av_err2str(ret));
      break;
    }

    while ((ret = avcodec_send_frame(ff->avctx, ff->nv12_frame)) == AVERROR(EAGAIN)) {
      while (avcodec_receive_packet(ff->avctx, ff->pkt) == 0) {
        write_video_packet(d);
      }
    }
    av_frame_unref(ff->nv12_frame);
    pending_queue_one(d);
    if (unlikely(ret < 0)) {
      fprintf(stderr, "ERROR: avcodec_send_frame: %s\n", av_err2str(ret));
      break;
    }
    while (avcodec_receive_packet(ff->avctx, ff->pkt) == 0) {
      write_video_packet(d);
    }
  }
}

internal const struct pw_stream_events stream_events_video = {
    PW_VERSION_STREAM_EVENTS,
    .param_changed = on_param_changed_video,
    .process = on_process_video,
};

internal i32 closed_handler(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)m, (void)ret_error;
  struct Data *d = (struct Data *)userdata;
  pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
  return 0;
}

internal void setup_pipewire_video(struct Data *data) {
  i32 ret;
  screen_cast_portal(&data->pipewire_video);

  // 6945795ns->s for my primary monitor
  // TODO: get this number dynamically from pipewire
  data->ffmpeg_video.time_base = (AVRational){.num = 1'389'159, .den = 200'000'000};

  init_vulkan_device(&data->ffmpeg_video);
  const VkFormat *vk_formats = av_vkfmt_from_pixfmt(AV_PIX_FMT_BGRA);
  expect(vk_formats != 0 && vk_formats[0] != VK_FORMAT_UNDEFINED, "av_vkfmt_from_pixfmt(BGRA)");
  u64 *modifiers = 0;
  u32 num_modifiers = vulkan_drm_modifiers(data->ffmpeg_video.device_ref, vk_formats[0], &modifiers);
  expect(num_modifiers != 0);

  struct pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL);
  expect(props != 0);
  // Version 6 targets the stream by its never-reused object serial instead of
  // the deprecated, reusable node ID.
  ret = pw_properties_setf(props, PW_KEY_TARGET_OBJECT, "%lu", data->pipewire_video.pipewire_serial);
  expect(ret >= 0, "pw_properties_setf(PW_KEY_TARGET_OBJECT)");
  data->pipewire_video.context = pw_context_new(pw_main_loop_get_loop(data->loop), 0, 0);
  expect(data->pipewire_video.context != 0);
  data->pipewire_video.core = pw_context_connect_fd(data->pipewire_video.context, data->pipewire_video.fd, 0, 0);
  expect(data->pipewire_video.core != 0);

  ret = pw_core_add_listener(data->pipewire_video.core, &data->pipewire_video.core_listener, &core_events, data);

  // xdg-desktop-portal leaves a registry on the connection it hands over via
  // OpenPipeWireRemote (id 2 in the client id space), and its global events can
  // still be in flight. Allocate our own registry for that id before creating
  // the stream so those events are parsed as registry events instead of being
  // misdelivered to the stream's ClientNode proxy, which also gets id 2.
  data->pipewire_video.registry = pw_core_get_registry(data->pipewire_video.core, PW_VERSION_REGISTRY, 0);
  expect(data->pipewire_video.registry != 0, "pw_core_get_registry");

  // TODO: name
  data->pipewire_video.stream = pw_stream_new(data->pipewire_video.core, "instant-replay", props);
  expect(data->pipewire_video.stream != 0);
  pw_stream_add_listener(data->pipewire_video.stream, &data->pipewire_video.stream_listener, &stream_events_video, data);

  ret = sd_bus_match_signal(data->pipewire_video.bus, 0, 0, 0, "org.freedesktop.portal.Session", "Closed", closed_handler, data);
  expect(ret >= 0);

  struct spa_source *dbus_source = pw_loop_add_io(pw_main_loop_get_loop(data->loop), sd_bus_get_fd(data->pipewire_video.bus), SPA_IO_IN, 0, dbus_process, &data->pipewire_video);
  expect(dbus_source != 0);

  {
    struct spa_pod_dynamic_builder b;
    spa_pod_dynamic_builder_init(&b, 0, 0, 4096);

    const struct spa_pod *params[3];
    u32 num_params = 0;

    struct spa_pod_frame frames[2];
    spa_pod_builder_push_object(&b.b, &frames[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&b.b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), 0);
    spa_pod_builder_prop(&b.b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
    spa_pod_builder_push_choice(&b.b, &frames[1], SPA_CHOICE_Enum, 0);
    for (u32 i = 0; i < num_modifiers; i++) {
      spa_pod_builder_long(&b.b, (i64)modifiers[i]);
    }
    spa_pod_builder_pop(&b.b, &frames[1]);
    spa_pod_builder_add(&b.b, SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRA), SPA_FORMAT_VIDEO_size,
                        SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1080, 1920), &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(4096, 4096)), SPA_FORMAT_VIDEO_framerate,
                        SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(0, 1), &SPA_FRACTION(0, 1), &SPA_FRACTION(60, 1)), 0);
    params[num_params++] = spa_pod_builder_pop(&b.b, &frames[0]);

    // Shared-memory fallback. If it wins, on_param_changed fails fast instead
    // of silently encoding from CPU memory.
    params[num_params++] = spa_pod_builder_add_object(&b.b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
                                                      SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRA), SPA_FORMAT_VIDEO_size,
                                                      SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1080, 1920), &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(4096, 4096)), SPA_FORMAT_VIDEO_framerate,
                                                      SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(0, 1), &SPA_FRACTION(0, 1), &SPA_FRACTION(60, 1)));

    params[num_params++] =
        spa_pod_builder_add_object(&b.b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));

    ret = pw_stream_connect(data->pipewire_video.stream, PW_DIRECTION_INPUT, PW_ID_ANY, (enum pw_stream_flags)PW_STREAM_FLAG_AUTOCONNECT, params, num_params);
    expect(ret == 0);
    spa_pod_dynamic_builder_clean(&b);
  }
  free(modifiers);
  modifiers = 0;
}

internal void on_param_changed_audio(void *userdata, u32 id, const struct spa_pod *param) {
  struct AudioSource *src = (struct AudioSource *)userdata;
  struct Data *d = src->d;

  if (param == NULL || id != SPA_PARAM_Format) {
    return;
  }
  struct spa_audio_info_raw info;
  i32 ret = spa_format_audio_raw_parse(param, &info);
  expect(ret >= 0);

  // The encoder feeds libopus directly from the PipeWire buffer: no conversion
  // or resampling stage. Reject anything else instead of silently adding one.
  if (info.format != SPA_AUDIO_FORMAT_F32 || info.channels != AUDIO_CHANNELS || info.rate != AUDIO_SAMPLE_RATE) {
    fprintf(stderr, "ERROR: unsupported %s format %s, %u ch, %u Hz (want F32, %u ch, %u Hz)\n", src->name, spa_debug_type_find_name(spa_type_audio_format, info.format), info.channels, info.rate,
            (u32)AUDIO_CHANNELS, (u32)AUDIO_SAMPLE_RATE);
    fail_stream(d, "unsupported audio format");
    return;
  }

  src->pw.format = info.format;
  atomic_store(&src->pw.rate, info.rate);
  printf("Got %s params: %u Hz, %u ch, %u\n", src->name, info.rate, info.channels, info.format);
  maybe_finish_negotiation(d);
}

internal void on_process_audio(void *userdata) {
  struct AudioSource *src = (struct AudioSource *)userdata;
  struct FFmpegAudioData *ff = src->stem;

  struct pw_buffer *b = pw_stream_dequeue_buffer(src->pw.stream);
  if (unlikely(b == 0)) {
    pw_log_warn("out of buffers: %m");
    return;
  }

  // During negotiation and encoder setup the audio side is disabled.
  if (unlikely(atomic_load(&src->d->audio_active) == 0 || ff->avctx == 0)) {
    pw_stream_queue_buffer(src->pw.stream, b);
    return;
  }

  struct spa_buffer *buf = b->buffer;
  struct spa_data *sd = &buf->datas[0];
  if (unlikely(sd->data == 0 || sd->chunk == 0)) {
    pw_stream_queue_buffer(src->pw.stream, b);
    return;
  }

  u32 offset = sd->chunk->offset;
  if (unlikely(offset > sd->maxsize)) {
    offset = 0;
  }
  u32 size = sd->chunk->size;
  if (size > sd->maxsize - offset) {
    size = sd->maxsize - offset;
  }
  u32 n_frames = size / AUDIO_FRAME_BYTES;
  if (unlikely(n_frames == 0)) {
    pw_stream_queue_buffer(src->pw.stream, b);
    return;
  }

  // pw_buffer.time is the graph-clock timestamp of this capture cycle in
  // nanoseconds, the same CLOCK_MONOTONIC domain as the video SPA_META_Header
  // PTS. Fall back to the pw_time snapshot if a producer leaves it unset.
  u64 timestamp_ns = b->time;
  if (unlikely(timestamp_ns == 0)) {
    struct pw_time t;
    if (pw_stream_get_time_n(src->pw.stream, &t, sizeof(t)) >= 0 && t.now > 0) {
      timestamp_ns = (u64)t.now;
    } else {
      timestamp_ns = pw_stream_get_nsec(src->pw.stream);
    }
  }

  audio_source_append(src, (const u8 *)sd->data + offset, n_frames, (i64)timestamp_ns);

  pw_stream_queue_buffer(src->pw.stream, b);
}

internal const struct pw_stream_events stream_events_audio = {
    PW_VERSION_STREAM_EVENTS,
    .param_changed = on_param_changed_audio,
    .process = on_process_audio,
};

internal void setup_pipewire_audio_core(struct Data *data) {
  struct PipeWireAudioCore *core = &data->audio_core;
  // Dedicated thread for audio so video filter/encode work on the main loop
  // cannot stall the audio process callbacks (which caused dropped buffers).
  core->thread_loop = pw_thread_loop_new("instant-replay-audio", 0);
  expect(core->thread_loop != 0, "pw_thread_loop_new");
  core->context = pw_context_new(pw_thread_loop_get_loop(core->thread_loop), 0, 0);
  expect(core->context != 0);
  core->core = pw_context_connect(core->context, 0, 0);
  expect(core->core != 0);
  pw_core_add_listener(core->core, &core->core_listener, &core_events, data);
  core->registry = pw_core_get_registry(core->core, PW_VERSION_REGISTRY, 0);
  expect(core->registry != 0);
  i32 ret = pw_thread_loop_start(core->thread_loop);
  expect(ret == 0, "pw_thread_loop_start");
  data->audio_thread_loop_running = 1;
}

// Both audio streams share one core/connection; pw_stream is per-node, not
// per-connection. capture_sink selects the sink monitor path, so it must be
// false for a source node or WirePlumber will target the default sink instead.
internal void setup_pipewire_audio(struct Data *data, struct AudioSource *src, const c8 *name, const c8 *target, u32 capture_sink) {
  struct PipeWireAudioData *pw = &src->pw;
  src->d = data;
  src->name = name;
  atomic_store(&src->first_ns, -1);

  struct pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Monitor", PW_KEY_TARGET_OBJECT, target, NULL);
  expect(props != 0);
  if (capture_sink) {
    expect(pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true") >= 0);
  }

  pw_thread_loop_lock(data->audio_core.thread_loop);
  pw->stream = pw_stream_new(data->audio_core.core, name, props);
  expect(pw->stream != 0);
  pw_stream_add_listener(pw->stream, &pw->stream_listener, &stream_events_audio, src);
  u8 buffer[2048];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
  const u32 num_params = 1;
  const struct spa_pod *params[num_params];
  params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32, .channels = AUDIO_CHANNELS, .rate = AUDIO_SAMPLE_RATE));
  i32 ret = pw_stream_connect(pw->stream, PW_DIRECTION_INPUT, PW_ID_ANY, (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params, num_params);
  pw_thread_loop_unlock(data->audio_core.thread_loop);
  expect(ret == 0);
}

internal void init_ffmpeg_audio(struct FFmpegAudioData *data, u32 sample_rate) {
  const AVCodec *codec = avcodec_find_encoder_by_name("libopus");
  expect(codec != 0, "avcodec_find_encoder_by_name");
  data->avctx = avcodec_alloc_context3(codec);
  expect(data->avctx != 0, "avcodec_alloc_context3");
  data->avctx->sample_fmt = AV_SAMPLE_FMT_FLT;
  data->avctx->sample_rate = (i32)sample_rate;
  data->avctx->bit_rate = 96'000;
  av_channel_layout_default(&data->avctx->ch_layout, AUDIO_CHANNELS);
  AVDictionary *opts = NULL;
  // "application" can be "voip", "audio", or "lowdelay"
  av_dict_set(&opts, "application", "audio", 0);
  // VBR mode: "off", "on", "constrained"
  av_dict_set(&opts, "vbr", "on", 0);
  // Complexity 0-10 (10 is highest quality)
  av_dict_set(&opts, "compression_level", "10", 0);
  // Frame duration in ms (2.5, 5, 10, 20, 40, 60)
  av_dict_set(&opts, "frame_duration", "20", 0);

  i32 ret = avcodec_open2(data->avctx, codec, &opts);
  expect(ret == 0);
  av_dict_free(&opts);

  data->frame = av_frame_alloc();
  expect(data->frame != 0);
  data->pkt = av_packet_alloc();
  expect(data->pkt != 0);

  data->frame->nb_samples = data->avctx->frame_size;
  data->frame->format = data->avctx->sample_fmt;
  data->frame->sample_rate = data->avctx->sample_rate;

  av_channel_layout_copy(&data->frame->ch_layout, &data->avctx->ch_layout);

  ret = av_frame_get_buffer(data->frame, 0);
  expect(ret == 0);
}

internal void free_ffmpeg_audio(struct FFmpegAudioData *data) {
  av_packet_free(&data->pkt);
  av_frame_free(&data->frame);
  avcodec_free_context(&data->avctx);
  free(data->fifo);
  data->fifo = 0;
}

internal void signal_handler(void *userdata, i32 signal) {
  (void)signal;
  struct Data *d = (struct Data *)userdata;
  pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
}

internal void audio_watchdog(void *userdata, u64 expirations) {
  (void)expirations;
  struct Data *d = (struct Data *)userdata;
  u64 now = monotonic_ns();

  if (atomic_load(&d->start_ns) == -1) {
    if (now - atomic_load(&d->watchdog_start_ns) >= 2u * (u64)SPA_NSEC_PER_SEC) {
      fprintf(stderr, "ERROR: timed out waiting for video/input/output to start\n");
      atomic_store(&d->failed, 1);
      pw_main_loop_quit(d->loop);
    }
    return;
  }

  u64 stall = (u64)SPA_NSEC_PER_SEC;
  u64 output_last = atomic_load(&d->audio_output.last_delivery_ns);
  u64 input_last = atomic_load(&d->audio_input.last_delivery_ns);
  if ((output_last != 0 && now - output_last > stall) || (input_last != 0 && now - input_last > stall)) {
    puts("audio source stalled, ending recording");
    pw_main_loop_quit(d->loop);
  }
}

int main(int argc, char *argv[]) {
  (void)argc, (void)argv;
  i32 ret;
  // setvbuf(stdout, NULL, _IONBF, 0);

  // pw_loop_add_signal() installs a signalfd and blocks the signal only in the
  // calling thread. Block them before creating any thread (e.g. the audio
  // thread loop) so every thread inherits the mask and the signal stays pending
  // for the main loop's signalfd instead of killing a worker by default action.
  sigset_t stop_signals;
  sigemptyset(&stop_signals);
  sigaddset(&stop_signals, SIGINT);
  sigaddset(&stop_signals, SIGHUP);
  sigaddset(&stop_signals, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &stop_signals, NULL);

  struct Data data = {0};
  data.start_ns = -1;
  data.video_first_ns = -1;
  pthread_mutex_init(&data.mux_mutex, 0);

  pw_init(&argc, &argv);

  data.loop = pw_main_loop_new(0);
  expect(data.loop != 0);

  setup_pipewire_video(&data);
  setup_pipewire_audio_core(&data);
  data.audio_output.stem = &data.ffmpeg_audio_output;
  setup_pipewire_audio(&data, &data.audio_output, "instant-replay-output", TARGET_OUTPUT_NODE, 1);
  data.audio_input.stem = &data.ffmpeg_audio_input;
  setup_pipewire_audio(&data, &data.audio_input, "instant-replay-input", TARGET_INPUT_NODE, 0);

  atomic_store(&data.watchdog_start_ns, monotonic_ns());
  data.watchdog = pw_loop_add_timer(pw_main_loop_get_loop(data.loop), audio_watchdog, &data);
  expect(data.watchdog != 0, "pw_loop_add_timer");
  struct timespec watchdog_interval = {.tv_sec = 0, .tv_nsec = 250'000'000};
  pw_loop_update_timer(pw_main_loop_get_loop(data.loop), data.watchdog, &watchdog_interval, &watchdog_interval, false);

  pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGINT, signal_handler, &data);
  pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGHUP, signal_handler, &data);
  pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGTERM, signal_handler, &data);

  // TODO: ways to close: signals, wayland close, org.freedesktop.portal.Session::Closed,
  // org.freedesktop.portal.Session.Close
  pw_main_loop_run(data.loop);
  if (unlikely(atomic_load(&data.failed) != 0)) {
    goto cleanup;
  }
  expect(atomic_load(&data.pipewire_video.format_negotiated) == 1 && atomic_load(&data.audio_output.pw.rate) != 0 && atomic_load(&data.audio_input.pw.rate) != 0);

  init_ffmpeg_video(&data.ffmpeg_video, data.pipewire_video.width, data.pipewire_video.height, data.capture_format, data.color_space, data.color_range);

  // Hold the audio thread lock while creating the encoders/limiter/muxer so no
  // audio process callback can observe a half-initialized state.
  pw_thread_loop_lock(data.audio_core.thread_loop);
  init_ffmpeg_audio(&data.ffmpeg_audio_mixed, atomic_load(&data.audio_output.pw.rate));
  init_ffmpeg_audio(&data.ffmpeg_audio_output, atomic_load(&data.audio_output.pw.rate));
  init_ffmpeg_audio(&data.ffmpeg_audio_input, atomic_load(&data.audio_input.pw.rate));
  init_audio_limiter(&data.audio_limiter, data.ffmpeg_audio_mixed.avctx->frame_size);
  init_output(&data);
  atomic_store(&data.watchdog_start_ns, monotonic_ns());
  atomic_store(&data.audio_active, 1);
  pw_thread_loop_unlock(data.audio_core.thread_loop);

  pw_main_loop_run(data.loop);

  if (data.ffmpeg_video.avctx != 0) {
    (void)av_buffersrc_add_frame_flags(data.ffmpeg_video.buffersrc_ctx, NULL, 0);
    while (av_buffersink_get_frame(data.ffmpeg_video.buffersink_ctx, data.ffmpeg_video.nv12_frame) >= 0) {
      while ((ret = avcodec_send_frame(data.ffmpeg_video.avctx, data.ffmpeg_video.nv12_frame)) == AVERROR(EAGAIN)) {
        while (avcodec_receive_packet(data.ffmpeg_video.avctx, data.ffmpeg_video.pkt) == 0) {
          write_video_packet(&data);
        }
      }
      av_frame_unref(data.ffmpeg_video.nv12_frame);
      pending_queue_one(&data);
    }
    pending_queue_all(&data);

    while ((ret = avcodec_send_frame(data.ffmpeg_video.avctx, NULL)) == AVERROR(EAGAIN)) {
      while (avcodec_receive_packet(data.ffmpeg_video.avctx, data.ffmpeg_video.pkt) == 0) {
        write_video_packet(&data);
      }
    }
    while (avcodec_receive_packet(data.ffmpeg_video.avctx, data.ffmpeg_video.pkt) == 0) {
      write_video_packet(&data);
    }
  }

  // Stop the audio thread first so no process callback races the drain.
  if (data.audio_thread_loop_running) {
    pw_thread_loop_stop(data.audio_core.thread_loop);
    data.audio_thread_loop_running = 0;
  }

  if (data.ffmpeg_audio_mixed.avctx != 0) {
    flush_mixed_audio(&data);
    flush_audio(&data, &data.ffmpeg_audio_output);
    flush_audio(&data, &data.ffmpeg_audio_input);
  }
  finish_output(&data);

cleanup:
  if (data.audio_thread_loop_running) {
    pw_thread_loop_stop(data.audio_core.thread_loop);
    data.audio_thread_loop_running = 0;
  }
  atomic_store(&data.audio_active, 0);

  avfilter_graph_free(&data.ffmpeg_video.filter_graph);
  av_frame_free(&data.ffmpeg_video.drm_frame);
  av_frame_free(&data.ffmpeg_video.nv12_frame);
  av_packet_free(&data.ffmpeg_video.pkt);
  avcodec_free_context(&data.ffmpeg_video.avctx);
  av_buffer_unref(&data.ffmpeg_video.src_frames_ref);
  av_buffer_unref(&data.ffmpeg_video.frames_ref);
  av_buffer_unref(&data.ffmpeg_video.device_ref);

  avfilter_graph_free(&data.audio_limiter.graph);
  av_frame_free(&data.audio_limiter.in_frame);
  av_frame_free(&data.audio_limiter.out_frame);

  free_ffmpeg_audio(&data.ffmpeg_audio_mixed);
  free_ffmpeg_audio(&data.ffmpeg_audio_output);
  free_ffmpeg_audio(&data.ffmpeg_audio_input);

  if (data.ofmt_ctx != 0) {
    if (data.ofmt_ctx->pb != 0) {
      avio_closep(&data.ofmt_ctx->pb);
    }
    avformat_free_context(data.ofmt_ctx);
    data.ofmt_ctx = 0;
  }

  pending_queue_all(&data);
  pw_stream_destroy(data.pipewire_video.stream);
  if (data.audio_core.thread_loop != 0) {
    pw_stream_destroy(data.audio_output.pw.stream);
    pw_stream_destroy(data.audio_input.pw.stream);
  }
  pw_proxy_destroy((struct pw_proxy *)data.pipewire_video.registry);
  if (data.audio_core.registry != 0) {
    pw_proxy_destroy((struct pw_proxy *)data.audio_core.registry);
  }
  // pw_loop_destroy_source(pw_main_loop_get_loop(data.loop), dbus_source);
  // pw_loop_destroy_source(pw_main_loop_get_loop(data.loop), wl_source);
  // pw_loop_destroy_source(pw_main_loop_get_loop(data.loop), signal_source);
  if (data.watchdog != 0) {
    pw_loop_destroy_source(pw_main_loop_get_loop(data.loop), data.watchdog);
    data.watchdog = 0;
  }
  pw_core_disconnect(data.pipewire_video.core);
  if (data.audio_core.core != 0) {
    pw_core_disconnect(data.audio_core.core);
  }
  pw_context_destroy(data.pipewire_video.context);
  if (data.audio_core.context != 0) {
    pw_context_destroy(data.audio_core.context);
  }
  if (data.audio_core.thread_loop != 0) {
    pw_thread_loop_destroy(data.audio_core.thread_loop);
  }
  pw_main_loop_destroy(data.loop);
  pthread_mutex_destroy(&data.mux_mutex);

  sd_bus_flush_close_unref(data.pipewire_video.bus);
  return data.failed != 0 ? 1 : 0;
}
