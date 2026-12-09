#define _DEFAULT_SOURCE 1
#define _POSIX_C_SOURCE 202405L
#include <fcntl.h>
#include <limits.h>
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

#include <spa/debug/types.h>
#include <spa/param/video/format-utils.h>

#include <systemd/sd-bus-protocol.h>
#include <systemd/sd-bus.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/opt.h>

#include "instant-replay-common.h"

#define DESTINATION "org.freedesktop.portal.Desktop"
#define PATH "/org/freedesktop/portal/desktop"
#define INTERFACE "org.freedesktop.portal.ScreenCast"
#define CREATE_SESSION_TOKEN "session_token"
#define SELECT_SOURCES_TOKEN "source_select_token"
#define CAPTURE_STARTED_TOKEN "capture_token"
#define PATH_MAX_LENGTH 128

struct FFmpegData {
  AVCodecContext *avctx;
  AVRational time_base;
  AVBufferRef *device_ref;
  AVBufferRef *frames_ref;
  AVFrame *frame;
  AVPacket *pkt;
  AVFormatContext *ofmt_ctx;
  AVStream *out_stream;
};

struct Data {
  struct FFmpegData ffmpeg_data;
  struct pw_core *core;
  struct pw_main_loop *loop;
  struct pw_stream *stream;
  struct spa_hook stream_listener;
  struct spa_hook core_listener;
  struct spa_video_info format;
  u32 width;
  u32 height;
  i64 first;
  i64 last;
};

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
  volatile u32 node_id;
  volatile u32 session_created;
  volatile u32 source_selected;
  c8 session_handle[PATH_MAX_LENGTH];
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

internal i32 request_handler(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)ret_error;
  struct State *state = (struct State *)userdata;
  i32 ret;
  u32 response;
  ret = sd_bus_message_read_basic(m, 'u', &response);
  expect(response == 0);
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
      sd_bus_message_read_basic(m, 's', &key);
      if (memcmp(key, "streams", sizeof("streams")) == 0) {
        sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, "a(ua{sv})");
        while ((ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "(ua{sv})")) > 0) {
          while ((ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_STRUCT, "ua{sv}")) > 0) {
            // TODO: using node_id is deprecated
            expect(state->node_id == 0);
            u32 node_id;
            ret = sd_bus_message_read_basic(m, 'u', &node_id);
            expect(ret >= 0);
            state->node_id = node_id;
            ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
            expect(ret >= 0);
            while ((ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
              const c8 *key1;
              const c8 *variant_signature;
              ret = sd_bus_message_read_basic(m, 's', &key1);
              expect(ret >= 0);
              ret = sd_bus_message_peek_type(m, 0, &variant_signature);
              expect(ret >= 0);
              ret = sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, variant_signature);
              expect(ret >= 0);
              if (memcmp(variant_signature, "s", sizeof("s")) == 0) {
                const c8 *str_value;
                ret = sd_bus_message_read_basic(m, 's', &str_value);
                expect(ret >= 0);
              } else if (memcmp(variant_signature, "i", sizeof("i")) == 0) {
                i32 int_value;
                ret = sd_bus_message_read_basic(m, 'i', &int_value);
                expect(ret >= 0);
              } else if (memcmp(variant_signature, "b", sizeof("b")) == 0) {
                i32 bool_value;
                ret = sd_bus_message_read_basic(m, 'b', &bool_value);
                expect(ret >= 0);
              }
            }
          }
        }
      }
    }
  } else {
    fprintf(stderr, "Error, unknown %s\n", path);
  }
  return 0;
}

struct PipeWireInfo {
  sd_bus *bus;
  u32 node_id;
  i32 fd;
};

internal void screen_cast_portal(struct PipeWireInfo *info) {
  i32 ret;

  ret = sd_bus_default_user(&info->bus);
  expect(ret >= 0);

  // uint32_t cursor_modes = get_property_uint32_t(info->bus, "AvailableCursorModes");
  // assert((cursor_modes & 0x1) != 0);
  // uint32_t source_types = get_property_uint32_t(info->bus, "AvailableSourceTypes");
  // assert(source_types & 2);

  struct State state = {};

  ret = sd_bus_match_signal(info->bus, 0, 0, 0, "org.freedesktop.portal.Request", 0, request_handler, &state);
  expect(ret >= 0);
  ret = sd_bus_match_signal(info->bus, 0, 0, 0, "org.freedesktop.portal.Session", 0, request_handler, &state);
  expect(ret >= 0);

  call_method_screen_cast(info->bus, "CreateSession", 0, "a{sv}", 2, "handle_token", "s", CREATE_SESSION_TOKEN, "session_handle_token", "s", "capture_session_token");
  WAIT_FOR_BUS_PROCESS(info->bus, state.session_created);
  call_method_screen_cast(info->bus, "SelectSources", 0, "oa{sv}", state.session_handle, 5, "handle_token", "s", SELECT_SOURCES_TOKEN, "types", "u", 1, "multiple", "b", 0, "cursor_mode", "u", 2,
                          "persist_mode", "u", 0);
  WAIT_FOR_BUS_PROCESS(info->bus, state.source_selected);
  call_method_screen_cast(info->bus, "Start", 0, "osa{sv}", state.session_handle, "", 1, "handle_token", "s", CAPTURE_STARTED_TOKEN);
  WAIT_FOR_BUS_PROCESS(info->bus, state.node_id != 0);
  info->node_id = state.node_id;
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
  struct PipeWireInfo *info = (struct PipeWireInfo *)userdata;
  while (sd_bus_process(info->bus, 0) != 0) {
  }
}

internal int do_quit(struct spa_loop *loop, bool async, uint32_t seq, const void *data, size_t size, void *user_data) {
  (void)loop, (void)async, (void)seq, (void)data, (void)size;
  struct Data *d = (struct Data *)user_data;
  pw_main_loop_quit(d->loop);
  return 0;
}

internal void on_error(void *userdata, u32 id, i32 seq, i32 res, const c8 *message) {
  (void)userdata;
  struct Data *d = (struct Data *)userdata;
  fprintf(stderr, "ERROR: %d, %d, %d, %s\n", id, seq, res, message);
  pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
  pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
}

internal const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_error,
};

internal void init_ffmpeg(struct FFmpegData *data, u32 width, u32 height) {
  const AVCodec *codec = avcodec_find_encoder_by_name("av1_vulkan");
  expect(codec != 0, "avcodec_find_encoder_by_name");
  data->avctx = avcodec_alloc_context3(codec);
  expect(data->avctx != 0, "avcodec_alloc_context3");

  data->avctx->width = (i32)width;
  data->avctx->height = (i32)height;
  data->avctx->time_base = data->time_base;
  // data->avctx->framerate = ;
  data->avctx->pix_fmt = AV_PIX_FMT_VULKAN;
  data->avctx->bit_rate = 4'000'000;

  i32 ret = av_hwdevice_ctx_create(&data->device_ref, AV_HWDEVICE_TYPE_VULKAN, NULL, NULL, 0);
  expect(ret == 0);

  data->frames_ref = av_hwframe_ctx_alloc(data->device_ref);
  expect(data->frames_ref != 0);
  AVHWFramesContext *fc = (AVHWFramesContext *)data->frames_ref->data;
  expect(fc != 0);
  fc->format = AV_PIX_FMT_VULKAN;
  fc->sw_format = AV_PIX_FMT_NV12;
  fc->width = (i32)width;
  fc->height = (i32)height;
  fc->initial_pool_size = 20;
  ret = av_hwframe_ctx_init(data->frames_ref);
  expect(ret == 0);

  data->avctx->hw_frames_ctx = av_buffer_ref(data->frames_ref);
  expect(data->avctx->hw_frames_ctx != 0);
  data->avctx->hw_device_ctx = av_buffer_ref(data->frames_ref);
  expect(data->avctx->hw_device_ctx != 0);

  // av_opt_set_int(data->avctx->priv_data, "qp", 30, 0);
  // av_opt_set_int(data->avctx->priv_data, "quality", 5, 0);

  ret = avcodec_open2(data->avctx, codec, NULL);
  expect(ret == 0);

  data->frame = av_frame_alloc();
  expect(data->frame != 0);
  data->pkt = av_packet_alloc();
  expect(data->pkt != 0);
}

internal void test_save_mkv(struct FFmpegData *data) {
  i32 ret = avformat_alloc_output_context2(&data->ofmt_ctx, 0, 0, "output.mkv");
  expect(ret >= 0);
  expect(data->ofmt_ctx);

  data->out_stream = avformat_new_stream(data->ofmt_ctx, 0);
  expect(data->out_stream);

  ret = avcodec_parameters_from_context(data->out_stream->codecpar, data->avctx);
  expect(ret >= 0);
  if (data->out_stream->codecpar->codec_tag) {
    puts("data->out_stream->codecpar->codec_tag");
  }
  data->out_stream->codecpar->codec_tag = 0;
  if (data->out_stream->time_base.num != data->avctx->time_base.num || data->out_stream->time_base.den != data->avctx->time_base.den) {
    puts("data->out_stream->time_base = data->avctx->time_base");
  }
  data->out_stream->time_base = data->avctx->time_base;

  if (!(data->ofmt_ctx->oformat->flags & AVFMT_NOFILE)) {
    ret = avio_open(&data->ofmt_ctx->pb, "output.mkv", AVIO_FLAG_WRITE);
    expect(ret >= 0);
  }

  ret = avformat_write_header(data->ofmt_ctx, 0);
  expect(ret >= 0);

  if (data->ofmt_ctx->oformat->flags & AVFMT_GLOBALHEADER) {
    data->avctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    puts("data->avctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER");
  }
}

internal void test_save_mkv_pkt(struct FFmpegData *data) {
  av_packet_rescale_ts(data->pkt, data->avctx->time_base, data->out_stream->time_base);

  data->pkt->stream_index = data->out_stream->index;

  i32 ret = av_interleaved_write_frame(data->ofmt_ctx, data->pkt);
  expect(ret >= 0);

  av_packet_unref(data->pkt);
}

internal void test_save_mkv_done(struct FFmpegData *data) {
  av_write_trailer(data->ofmt_ctx);
  if (!(data->ofmt_ctx->oformat->flags & AVFMT_NOFILE)) {
    avio_closep(&data->ofmt_ctx->pb);
  }

  avformat_free_context(data->ofmt_ctx);
}

internal void on_param_changed(void *userdata, u32 id, const struct spa_pod *param) {
  struct Data *d = userdata;

  if (param == 0 || id != SPA_PARAM_Format) {
    return;
  }

  i32 ret = spa_format_parse(param, &d->format.media_type, &d->format.media_subtype);
  if (ret < 0) {
    return;
  }

  if (d->format.media_type != SPA_MEDIA_TYPE_video || d->format.media_subtype != SPA_MEDIA_SUBTYPE_raw) {
    return;
  }

  ret = spa_format_video_raw_parse(param, &d->format.info.raw);
  if (ret < 0) {
    return;
  }

  printf("got video format:\n");
  printf("  format: %d (%s)\n", d->format.info.raw.format, spa_debug_type_find_name(spa_type_video_format, d->format.info.raw.format));
  printf("  size: %dx%d\n", d->format.info.raw.size.width, d->format.info.raw.size.height);
  printf("  framerate: %d/%d\n", d->format.info.raw.framerate.num, d->format.info.raw.framerate.denom);

  d->width = d->format.info.raw.size.width;
  d->height = d->format.info.raw.size.height;
  pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
}

internal void on_process(void *userdata) {
  struct Data *d = userdata;
  struct pw_buffer *b;
  struct spa_buffer *buf;

  b = pw_stream_dequeue_buffer(d->stream);
  if (unlikely(b == 0)) {
    pw_log_warn("out of buffers: %m");
    return;
  }

  buf = b->buffer;
  if (buf->datas[0].data == 0) {
    puts("what is this?");
    pw_stream_queue_buffer(d->stream, b);
    return;
  }

  struct spa_meta_header *h = spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*h));
  expect(h);
  // printf("diff: %ld\n", h->pts - d->last);
  i64 pts;
  if (unlikely(d->first == -1)) {
    d->first = h->pts;
    pts = 0;
  } else {
    pts = (h->pts - d->first) / 6945795;
  }
  printf("pts: %ld\n", pts);
  // 1/192000, 0, 0
  // struct pw_time t;
  // pw_stream_get_time_n(d->stream, &t, sizeof(t));
  // printf("%u/%u, %lu, %lu\n", t.rate.num, t.rate.denom, t.ticks, t.delay);

  struct spa_data *sd = &buf->datas[0];
  printf("%p, %u\n", sd->data, sd->chunk->size);
  if (unlikely(sd->data == 0)) {
    return;
  }
  u32 size = sd->chunk->size;
  i32 stride = sd->chunk->stride;
  u8 *data = (u8 *)sd->data + sd->chunk->offset % sd->maxsize;
  printf("stride: %d, size %u, offset %u\n", stride, size, sd->chunk->offset);

  struct FFmpegData *ff = &d->ffmpeg_data;
  ff->frame->pts = pts;
  ff->frame->width = (i32)d->format.info.raw.size.width;
  ff->frame->height = (i32)d->format.info.raw.size.height;
  ff->frame->format = AV_PIX_FMT_NV12;

  // fill the frame
  avcodec_send_frame(ff->avctx, ff->frame);
  while (avcodec_receive_packet(ff->avctx, ff->pkt) == 0) {
    test_save_mkv_pkt(ff);
  }
  av_frame_unref(ff->frame);

  pw_stream_queue_buffer(d->stream, b);
}

internal const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .param_changed = on_param_changed,
    .process = on_process,
};

internal void signal_handler(void *userdata, i32 signal) {
  (void)signal;
  struct Data *d = (struct Data *)userdata;
  pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
}

internal i32 closed_handler(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)m, (void)ret_error;
  struct Data *d = (struct Data *)userdata;
  pw_loop_invoke(pw_main_loop_get_loop(d->loop), do_quit, SPA_ID_INVALID, NULL, 0, 0, d);
  return 0;
}

int main(int argc, char *argv[]) {
  (void)argc, (void)argv;
  struct PipeWireInfo pipewire_info = {.bus = 0};
  screen_cast_portal(&pipewire_info);

  struct Data data = {0};
  // 6945795ns->s for my primary monitor
  // TODO: get this number dynamically from pipewire
  data.ffmpeg_data.time_base = (AVRational){.num = 1'389'159, .den = 200'000'000};
  data.first = -1;
  i32 ret;

  pw_init(&argc, &argv);
  data.loop = pw_main_loop_new(0);
  expect(data.loop != 0);
  struct pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL);
  expect(props != 0);
  struct pw_context *context = pw_context_new(pw_main_loop_get_loop(data.loop), 0, 0);
  expect(context != 0);
  data.core = pw_context_connect_fd(context, pipewire_info.fd, 0, 0);
  expect(data.core != 0);

  ret = pw_core_add_listener(data.core, &data.core_listener, &core_events, &data);

  // TODO: name
  data.stream = pw_stream_new(data.core, "screen-capture", props);
  expect(data.stream != 0);
  pw_stream_add_listener(data.stream, &data.stream_listener, &stream_events, &data);

  ret = sd_bus_match_signal(pipewire_info.bus, 0, 0, 0, "org.freedesktop.portal.Session", "Closed", closed_handler, &data);
  expect(ret >= 0);

  // TODO: here
  struct spa_source *signal_source = pw_loop_add_signal(pw_main_loop_get_loop(data.loop), SIGINT, signal_handler, &data);
  expect(signal_source != 0);

  struct spa_source *dbus_source = pw_loop_add_io(pw_main_loop_get_loop(data.loop), sd_bus_get_fd(pipewire_info.bus), SPA_IO_IN, 0, dbus_process, &pipewire_info);
  expect(dbus_source != 0);

  {
    u8 buffer[2 * 1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const u32 num_params = 2;
    const struct spa_pod *params[num_params];
    params[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
                                           SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(2, SPA_VIDEO_FORMAT_YV12, SPA_VIDEO_FORMAT_I420), SPA_FORMAT_VIDEO_size,
                                           SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1080, 1920), &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(4096, 4096)), SPA_FORMAT_VIDEO_framerate,
                                           SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(0, 1), &SPA_FRACTION(0, 1), &SPA_FRACTION(60, 1)));
    params[1] =
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    ret = pw_stream_connect(data.stream, PW_DIRECTION_INPUT, pipewire_info.node_id, (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params, num_params);
    expect(ret == 0);
  }

  // TODO: ways to close: signals, wayland close, org.freedesktop.portal.Session::Closed,
  // org.freedesktop.portal.Session.Close
  pw_main_loop_run(data.loop);
  init_ffmpeg(&data.ffmpeg_data, data.width, data.height);
  test_save_mkv(&data.ffmpeg_data);
  pw_main_loop_run(data.loop);

  avcodec_send_frame(data.ffmpeg_data.avctx, NULL);
  while (avcodec_receive_packet(data.ffmpeg_data.avctx, data.ffmpeg_data.pkt) == 0) {
    test_save_mkv_pkt(&data.ffmpeg_data);
    av_packet_unref(data.ffmpeg_data.pkt);
  }
  test_save_mkv_done(&data.ffmpeg_data);

  av_packet_free(&data.ffmpeg_data.pkt);
  av_frame_free(&data.ffmpeg_data.frame);
  avcodec_free_context(&data.ffmpeg_data.avctx);
  av_buffer_unref(&data.ffmpeg_data.frames_ref);
  av_buffer_unref(&data.ffmpeg_data.device_ref);

  pw_stream_destroy(data.stream);
  // pw_loop_destroy_source(pw_main_loop_get_loop(data.loop), dbus_source);
  // pw_loop_destroy_source(pw_main_loop_get_loop(data.loop), wl_source);
  // pw_loop_destroy_source(pw_main_loop_get_loop(data.loop), signal_source);
  pw_core_disconnect(data.core);
  pw_context_destroy(context);
  pw_main_loop_destroy(data.loop);

  sd_bus_flush_close_unref(pipewire_info.bus);
  return 0;
}
