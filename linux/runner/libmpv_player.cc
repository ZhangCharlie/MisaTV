#include "libmpv_player.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dlfcn.h>
#include <flutter_linux/flutter_linux.h>
#include <gdk/gdk.h>
#if defined(GDK_WINDOWING_X11)
#include <gdk/gdkx.h>
#endif

#include <atomic>
#include <clocale>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Minimal libmpv C ABI (matches mpv 0.40 client.h / render.h / render_gl.h).
// Declared locally so the app does not require libmpv-dev headers at build time.
typedef struct mpv_handle mpv_handle;
typedef struct mpv_render_context mpv_render_context;

struct mpv_render_param {
  int type;
  void* data;
};

enum {
  kMpvRenderParamApiType = 1,
  kMpvRenderParamOpenGLInitParams = 2,
  kMpvRenderParamOpenGLFbo = 3,
  kMpvRenderParamFlipY = 4,
  kMpvRenderParamX11Display = 8,
};

struct mpv_opengl_init_params {
  void* (*get_proc_address)(void* ctx, const char* name);
  void* get_proc_address_ctx;
  const char* extra_exts;
};

struct mpv_opengl_fbo {
  int fbo;
  int w;
  int h;
  int internal_format;
};

enum {
  kMpvEventNone = 0,
  kMpvEventShutdown = 1,
  kMpvEventStartFile = 6,
  kMpvEventEndFile = 7,
  kMpvEventFileLoaded = 8,
  kMpvEventVideoReconfig = 17,
  kMpvEventPlaybackRestart = 20,
  kMpvEventPropertyChange = 21,
};

enum {
  kMpvFormatString = 1,
  kMpvFormatFlag = 3,
  kMpvFormatInt64 = 4,
  kMpvFormatDouble = 5,
};

struct mpv_event {
  int event_id;
  int error;
  uint64_t reply_userdata;
  void* data;
};

struct mpv_event_property {
  const char* name;
  int format;
  void* data;
};

struct mpv_event_end_file {
  int reason;
  int error;
  const char* path;
};

typedef void (*MpvRenderUpdateFn)(void* ctx);
typedef void (*MpvWakeupFn)(void* ctx);

struct MpvApi {
  void* library = nullptr;
  mpv_handle* (*create)() = nullptr;
  int (*initialize)(mpv_handle*) = nullptr;
  void (*terminate_destroy)(mpv_handle*) = nullptr;
  int (*set_option_string)(mpv_handle*, const char*, const char*) = nullptr;
  int (*set_property_string)(mpv_handle*, const char*, const char*) = nullptr;
  int (*get_property)(mpv_handle*, const char*, int, void*) = nullptr;
  char* (*get_property_string)(mpv_handle*, const char*) = nullptr;
  void (*free)(void*) = nullptr;
  int (*command_async)(mpv_handle*, uint64_t, const char* const*) = nullptr;
  int (*observe_property)(mpv_handle*, uint64_t, const char*, int) = nullptr;
  void (*set_wakeup_callback)(mpv_handle*, MpvWakeupFn, void*) = nullptr;
  mpv_event* (*wait_event)(mpv_handle*, double) = nullptr;
  int (*render_context_create)(mpv_render_context**, mpv_handle*,
                               mpv_render_param*) = nullptr;
  void (*render_context_free)(mpv_render_context*) = nullptr;
  void (*render_context_render)(mpv_render_context*, mpv_render_param*) = nullptr;
  void (*render_context_set_update_callback)(mpv_render_context*,
                                             MpvRenderUpdateFn,
                                             void*) = nullptr;
  uint64_t (*render_context_update)(mpv_render_context*) = nullptr;

  template <typename T>
  bool Load(T& target, const char* name) {
    target = reinterpret_cast<T>(dlsym(library, name));
    return target != nullptr;
  }

  bool Init() {
    if (library != nullptr) return true;
    // libmpv's mp_create() rejects non-C LC_NUMERIC (Flutter GTK calls
    // setlocale(LC_ALL, "") at startup), so force C numeric formatting here.
    const char* current = std::setlocale(LC_NUMERIC, nullptr);
    const std::string current_str = current != nullptr ? current : "(unset)";
    if (current == nullptr ||
        (std::strcmp(current, "C") != 0 &&
         std::strcmp(current, "C.UTF-8") != 0)) {
      std::setlocale(LC_NUMERIC, "C");
      std::fprintf(stderr, "[libmpv] LC_NUMERIC set to C (was %s)\n",
                   current_str.c_str());
    }
    library = dlopen("libmpv.so.2", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
      std::fprintf(stderr, "[libmpv] dlopen failed: %s\n", dlerror());
      return false;
    }
    const bool ok =
        Load(create, "mpv_create") && Load(initialize, "mpv_initialize") &&
        Load(terminate_destroy, "mpv_terminate_destroy") &&
        Load(set_option_string, "mpv_set_option_string") &&
        Load(set_property_string, "mpv_set_property_string") &&
        Load(get_property, "mpv_get_property") &&
        Load(get_property_string, "mpv_get_property_string") &&
        Load(free, "mpv_free") &&
        Load(command_async, "mpv_command_async") &&
        Load(observe_property, "mpv_observe_property") &&
        Load(set_wakeup_callback, "mpv_set_wakeup_callback") &&
        Load(wait_event, "mpv_wait_event") &&
        Load(render_context_create, "mpv_render_context_create") &&
        Load(render_context_free, "mpv_render_context_free") &&
        Load(render_context_render, "mpv_render_context_render") &&
        Load(render_context_set_update_callback,
             "mpv_render_context_set_update_callback") &&
        Load(render_context_update, "mpv_render_context_update");
    if (!ok) {
      std::fprintf(stderr, "[libmpv] missing required symbol\n");
      dlclose(library);
      library = nullptr;
      return false;
    }
    std::fprintf(stderr, "[libmpv] loaded libmpv.so.2\n");
    return true;
  }
};

static MpvApi gApi;

#define IS_TYPE(value, type) \
  ((value) != nullptr && fl_value_get_type(value) == (type))

gboolean libmpv_player_is_available() {
  return gApi.Init() ? TRUE : FALSE;
}

static void* MpvGetProcAddress(void* ctx, const char* name) {
  (void)ctx;
  static void* (*egl_get_proc)(const char*) =
      reinterpret_cast<void* (*)(const char*)>(
          dlsym(RTLD_DEFAULT, "eglGetProcAddress"));
  if (egl_get_proc != nullptr) return egl_get_proc(name);
  return dlsym(RTLD_DEFAULT, name);
}

struct MpvPlayer;

G_DECLARE_FINAL_TYPE(MpvTexture, mpv_texture, FL, MPV_TEXTURE, FlTextureGL)
#define MPV_TEXTURE(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), mpv_texture_get_type(), MpvTexture))

struct _MpvTexture {
  FlTextureGL parent_instance;
  GLuint texture_id;
  GLuint fbo;
  int width;
  int height;
  MpvPlayer* player;
};

G_DEFINE_TYPE(MpvTexture, mpv_texture, fl_texture_gl_get_type())

struct MpvPlayer {
  int64_t native_id = 0;
  int64_t texture_id = 0;
  mpv_handle* mpv = nullptr;
  mpv_render_context* render_ctx = nullptr;
  MpvTexture* texture = nullptr;
  FlTextureRegistrar* tex_registrar = nullptr;
  FlEventChannel* event_channel = nullptr;
  std::thread event_thread;
  std::atomic<bool> stopped{false};
  std::mutex wake_mutex;
  std::condition_variable wake_cv;
  std::atomic<int> width{1280};
  std::atomic<int> height{720};
  std::string uri;
  guint frame_timer = 0;
};

struct EventPayload {
  FlEventChannel* channel;
  FlValue* value;
};

static gboolean SendEventOnMainThread(gpointer data) {
  std::unique_ptr<EventPayload> payload(static_cast<EventPayload*>(data));
  if (payload->channel != nullptr && payload->value != nullptr) {
    GError* error = nullptr;
    if (!fl_event_channel_send(payload->channel, payload->value, nullptr,
                               &error)) {
      if (error != nullptr) g_error_free(error);
    }
  }
  if (payload->value != nullptr) fl_value_unref(payload->value);
  return G_SOURCE_REMOVE;
}

static std::atomic<bool> gEventListening{false};

static void EmitEvent(MpvPlayer* player, FlValue* value) {
  if (player->event_channel == nullptr || !gEventListening.load()) {
    fl_value_unref(value);
    return;
  }
  g_main_context_invoke(nullptr, SendEventOnMainThread,
                        new EventPayload{player->event_channel, value});
}

static FlValue* MakeEvent(int64_t player_id, const char* type,
                          FlValue* extra = nullptr) {
  FlValue* map = fl_value_new_map();
  fl_value_set_string_take(map, "playerId", fl_value_new_int(player_id));
  fl_value_set_string_take(map, "type", fl_value_new_string(type));
  if (extra != nullptr && IS_TYPE(extra, FL_VALUE_TYPE_MAP)) {
    const size_t count = fl_value_get_length(extra);
    for (size_t i = 0; i < count; ++i) {
      FlValue* key = fl_value_get_map_key(extra, i);
      FlValue* val = fl_value_get_map_value(extra, i);
      fl_value_set_string(map, fl_value_get_string(key), fl_value_ref(val));
    }
  }
  return map;
}

static gboolean mpv_texture_populate(FlTextureGL* texture, uint32_t* target,
                                     uint32_t* name, uint32_t* width,
                                     uint32_t* height, GError** error) {
  (void)error;
  MpvTexture* self = MPV_TEXTURE(texture);
  MpvPlayer* player = self->player;
  if (player == nullptr || player->render_ctx == nullptr) return FALSE;

  const int w = player->width.load();
  const int h = player->height.load();
  if (w <= 0 || h <= 0) return FALSE;

  if (self->fbo == 0 || self->width != w || self->height != h) {
    if (self->fbo != 0) {
      glDeleteTextures(1, &self->texture_id);
      glDeleteFramebuffers(1, &self->fbo);
    }
    GLint prev_fbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGenFramebuffers(1, &self->fbo);
    glGenTextures(1, &self->texture_id);
    glBindFramebuffer(GL_FRAMEBUFFER, self->fbo);
    glBindTexture(GL_TEXTURE_2D, self->texture_id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           self->texture_id, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, prev_fbo);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
      std::fprintf(stderr, "[libmpv] FBO incomplete: 0x%x\n", status);
      return FALSE;
    }
    self->width = w;
    self->height = h;
    std::fprintf(stderr, "[libmpv] created FBO %u tex %u %dx%d\n", self->fbo,
                 self->texture_id, w, h);
  }

  static bool logged_gl = false;
  if (!logged_gl) {
    logged_gl = true;
    const GLubyte* version = glGetString(GL_VERSION);
    const GLubyte* renderer = glGetString(GL_RENDERER);
    std::fprintf(stderr, "[libmpv] GL_VERSION=%s GL_RENDERER=%s\n",
                 version != nullptr ? reinterpret_cast<const char*>(version)
                                    : "(unknown)",
                 renderer != nullptr ? reinterpret_cast<const char*>(renderer)
                                     : "(unknown)");
  }

  // mpv's OpenGL renderer expects a default VAO; Flutter's raster context may
  // have one bound with attributes that make Mesa crash on vertex fetch.
  GLint prev_vao = 0;
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prev_vao);
  if (prev_vao != 0) glBindVertexArray(0);
  const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
  if (scissor) glDisable(GL_SCISSOR_TEST);

  static bool logged_once = false;
  if (!logged_once) {
    logged_once = true;
    std::fprintf(stderr, "[libmpv] populate first call %dx%d\n", self->width,
                 self->height);
  }
  mpv_opengl_fbo fbo{static_cast<int>(self->fbo), self->width, self->height,
                     GL_RGBA8};
  mpv_render_param params[] = {
      {kMpvRenderParamOpenGLFbo, &fbo},
      {0, nullptr},
  };
  gApi.render_context_render(player->render_ctx, params);

  if (scissor) glEnable(GL_SCISSOR_TEST);
  if (prev_vao != 0) glBindVertexArray(static_cast<GLuint>(prev_vao));

  *target = GL_TEXTURE_2D;
  *name = self->texture_id;
  *width = static_cast<uint32_t>(self->width);
  *height = static_cast<uint32_t>(self->height);
  return TRUE;
}

static void mpv_texture_dispose(GObject* obj) {
  G_OBJECT_CLASS(mpv_texture_parent_class)->dispose(obj);
}

static void mpv_texture_class_init(MpvTextureClass* klass) {
  FL_TEXTURE_GL_CLASS(klass)->populate = mpv_texture_populate;
  G_OBJECT_CLASS(klass)->dispose = mpv_texture_dispose;
}

static void mpv_texture_init(MpvTexture* self) {
  self->texture_id = 0;
  self->fbo = 0;
  self->width = 0;
  self->height = 0;
  self->player = nullptr;
}

static void MpvRenderUpdate(void* ctx) {
  MpvPlayer* player = static_cast<MpvPlayer*>(ctx);
  static bool logged_once = false;
  if (!logged_once) {
    logged_once = true;
    std::fprintf(stderr, "[libmpv] render update callback fired\n");
  }
  if (player->tex_registrar != nullptr && player->texture != nullptr) {
    const gboolean ok = fl_texture_registrar_mark_texture_frame_available(
        player->tex_registrar, FL_TEXTURE(player->texture));
    static int log_count = 0;
    if (!ok || ++log_count == 1) {
      std::fprintf(stderr, "[libmpv] mark_frame_available=%d id=%lld\n", ok,
                   static_cast<long long>(player->texture_id));
    }
  }
}

static void MpvWakeup(void* ctx) {
  MpvPlayer* player = static_cast<MpvPlayer*>(ctx);
  {
    std::lock_guard<std::mutex> lock(player->wake_mutex);
  }
  player->wake_cv.notify_one();
}

static std::string GetStringProp(mpv_handle* mpv, const char* name) {
  char* raw = gApi.get_property_string(mpv, name);
  std::string result = raw != nullptr ? raw : "";
  if (raw != nullptr) gApi.free(raw);
  return result;
}

static double GetDoubleProp(mpv_handle* mpv, const char* name) {
  double value = 0;
  gApi.get_property(mpv, name, kMpvFormatDouble, &value);
  return value;
}

static void RefreshVideoParams(MpvPlayer* player) {
  const double w = GetDoubleProp(player->mpv, "video-params/w");
  const double h = GetDoubleProp(player->mpv, "video-params/h");
  if (w > 0 && h > 0) {
    const int iw = static_cast<int>(std::lround(w));
    const int ih = static_cast<int>(std::lround(h));
    // Cap texture size to avoid excessive GPU memory on 4K/HDR streams.
    const double scale = std::min(1.0, 1920.0 / std::max(iw, ih));
    player->width.store(std::max(2, static_cast<int>(iw * scale)));
    player->height.store(std::max(2, static_cast<int>(ih * scale)));
  }
  const double duration = GetDoubleProp(player->mpv, "duration");
  std::fprintf(stderr, "[libmpv] video params %.0fx%.0f -> %dx%d duration=%.2f\n",
               w, h, player->width.load(), player->height.load(), duration);
  g_autoptr(FlValue) extra = fl_value_new_map();
  fl_value_set_string_take(extra, "width",
                           fl_value_new_int(player->width.load()));
  fl_value_set_string_take(extra, "height",
                           fl_value_new_int(player->height.load()));
  fl_value_set_string_take(extra, "duration",
                           fl_value_new_int(static_cast<int64_t>(
                               std::max(0.0, duration) * 1000)));
  EmitEvent(player, MakeEvent(player->native_id, "initialized", extra));
}

static void MpvEventLoop(MpvPlayer* player) {
  while (!player->stopped.load()) {
    mpv_event* event = gApi.wait_event(player->mpv, 0.5);
    if (event == nullptr) continue;
    if (event->event_id != kMpvEventNone) {
      std::fprintf(stderr, "[libmpv] event %d\n", event->event_id);
    }
    switch (event->event_id) {
      case kMpvEventNone:
        break;
      case kMpvEventFileLoaded:
      case kMpvEventVideoReconfig:
        RefreshVideoParams(player);
        break;
      case kMpvEventPlaybackRestart: {
        g_autoptr(FlValue) extra = fl_value_new_map();
        fl_value_set_string_take(extra, "playing", fl_value_new_bool(TRUE));
        EmitEvent(player, MakeEvent(player->native_id, "playing", extra));
        break;
      }
      case kMpvEventPropertyChange: {
        mpv_event_property* prop =
            static_cast<mpv_event_property*>(event->data);
        if (prop == nullptr || prop->name == nullptr) break;
        if (std::strcmp(prop->name, "time-pos") == 0) {
          const double pos =
              prop->format == kMpvFormatDouble && prop->data != nullptr
                  ? *static_cast<double*>(prop->data)
                  : GetDoubleProp(player->mpv, "time-pos");
          g_autoptr(FlValue) extra = fl_value_new_map();
          fl_value_set_string_take(extra, "position",
                                   fl_value_new_int(static_cast<int64_t>(
                                       std::max(0.0, pos) * 1000)));
          EmitEvent(player, MakeEvent(player->native_id, "position", extra));
        } else if (std::strcmp(prop->name, "pause") == 0) {
          const bool paused =
              prop->format == kMpvFormatFlag && prop->data != nullptr
                  ? *static_cast<int*>(prop->data) != 0
                  : false;
          g_autoptr(FlValue) extra = fl_value_new_map();
          fl_value_set_string_take(extra, "paused",
                                   fl_value_new_bool(paused ? TRUE : FALSE));
          EmitEvent(player, MakeEvent(player->native_id, "pause", extra));
        } else if (std::strcmp(prop->name, "duration") == 0) {
          const double duration =
              prop->format == kMpvFormatDouble && prop->data != nullptr
                  ? *static_cast<double*>(prop->data)
                  : GetDoubleProp(player->mpv, "duration");
          g_autoptr(FlValue) extra = fl_value_new_map();
          fl_value_set_string_take(extra, "duration",
                                   fl_value_new_int(static_cast<int64_t>(
                                       std::max(0.0, duration) * 1000)));
          EmitEvent(player, MakeEvent(player->native_id, "duration", extra));
        }
        break;
      }
      case kMpvEventEndFile: {
        mpv_event_end_file* ef =
            static_cast<mpv_event_end_file*>(event->data);
        const std::string file_error =
            GetStringProp(player->mpv, "file-error");
        std::fprintf(stderr,
                     "[libmpv] end_file reason=%d error=%d file_error=%s\n",
                     ef != nullptr ? ef->reason : -1,
                     ef != nullptr ? ef->error : -1,
                     file_error.c_str());
        EmitEvent(player, MakeEvent(player->native_id, "completed"));
        break;
      }
      case kMpvEventShutdown:
        player->stopped.store(true);
        break;
      default:
        break;
    }
  }
}

struct _MpvPlugin {
  GObject parent_instance;
  FlTextureRegistrar* tex_registrar;
  FlEventChannel* event_channel;
  MpvTexture* shared_texture = nullptr;
  std::unordered_map<int64_t, std::unique_ptr<MpvPlayer>> players;
};

G_DECLARE_FINAL_TYPE(MpvPlugin, mpv_plugin, FL, MPV_PLUGIN, GObject)
#define MPV_PLUGIN(obj) \
  (G_TYPE_CHECK_INSTANCE_CAST((obj), mpv_plugin_get_type(), MpvPlugin))
G_DEFINE_TYPE(MpvPlugin, mpv_plugin, g_object_get_type())

static const char* ValueString(FlValue* args, const char* key,
                               const char* fallback = "") {
  if (args == nullptr || !IS_TYPE(args, FL_VALUE_TYPE_MAP)) return fallback;
  FlValue* value = fl_value_lookup_string(args, key);
  return IS_TYPE(value, FL_VALUE_TYPE_STRING) ? fl_value_get_string(value) : fallback;
}

static int64_t ValueInt(FlValue* args, const char* key, int64_t fallback = 0) {
  if (args == nullptr || !IS_TYPE(args, FL_VALUE_TYPE_MAP)) return fallback;
  FlValue* value = fl_value_lookup_string(args, key);
  return IS_TYPE(value, FL_VALUE_TYPE_INT) ? fl_value_get_int(value) : fallback;
}

static double ValueDouble(FlValue* args, const char* key,
                          double fallback = 0.0) {
  if (args == nullptr || !IS_TYPE(args, FL_VALUE_TYPE_MAP)) return fallback;
  FlValue* value = fl_value_lookup_string(args, key);
  if (IS_TYPE(value, FL_VALUE_TYPE_FLOAT)) return fl_value_get_float(value);
  if (IS_TYPE(value, FL_VALUE_TYPE_INT)) return static_cast<double>(fl_value_get_int(value));
  return fallback;
}

static bool ValueBool(FlValue* args, const char* key, bool fallback = false) {
  if (args == nullptr || !IS_TYPE(args, FL_VALUE_TYPE_MAP)) return fallback;
  FlValue* value = fl_value_lookup_string(args, key);
  return IS_TYPE(value, FL_VALUE_TYPE_BOOL) ? fl_value_get_bool(value) : fallback;
}

static void DestroyPlayer(MpvPlayer* player) {
  if (player->frame_timer != 0) {
    g_source_remove(player->frame_timer);
    player->frame_timer = 0;
  }
  player->stopped.store(true);
  player->wake_cv.notify_one();
  if (player->event_thread.joinable()) player->event_thread.join();
  if (player->render_ctx != nullptr) {
    gApi.render_context_set_update_callback(player->render_ctx, nullptr,
                                            nullptr);
    gApi.render_context_free(player->render_ctx);
    player->render_ctx = nullptr;
  }
  if (player->mpv != nullptr) {
    gApi.set_wakeup_callback(player->mpv, nullptr, nullptr);
    gApi.terminate_destroy(player->mpv);
    player->mpv = nullptr;
  }
}

static void mpv_plugin_handle_method_call(MpvPlugin* self,
                                          FlMethodCall* method_call) {
  const gchar* method = fl_method_call_get_name(method_call);
  FlValue* args = fl_method_call_get_args(method_call);
  g_autoptr(FlMethodResponse) response = nullptr;

  if (std::strcmp(method, "create") == 0) {
    if (!gApi.Init()) {
      response = FL_METHOD_RESPONSE(fl_method_error_response_new(
          "UNAVAILABLE", "libmpv.so.2 not found", nullptr));
    } else {
      std::unique_ptr<MpvPlayer> player(new MpvPlayer());
      player->tex_registrar = self->tex_registrar;
      player->event_channel = self->event_channel;
      const char* locale_before = std::setlocale(LC_NUMERIC, nullptr);
      std::setlocale(LC_NUMERIC, "C");
      std::fprintf(stderr, "[libmpv] LC_NUMERIC at create: %s\n",
                   locale_before != nullptr ? locale_before : "(unset)");
      player->mpv = gApi.create();
      std::fprintf(stderr, "[libmpv] mpv_create=%p\n",
                   static_cast<void*>(player->mpv));
      if (player->mpv == nullptr) {
        std::fprintf(stderr,
                     "[libmpv] mpv_create failed: sym=%p default=%p dlerror=%s\n",
                     reinterpret_cast<void*>(gApi.create),
                     dlsym(RTLD_DEFAULT, "mpv_create"),
                     dlerror() != nullptr ? dlerror() : "(none)");
        response = FL_METHOD_RESPONSE(
            fl_method_error_response_new("CREATE_FAILED", "mpv_create", nullptr));
      } else {
        const char* uri = ValueString(args, "uri");
        const char* gpu_api = ValueString(args, "gpuApi", "opengl");
        const char* hwdec = ValueString(args, "hwdec", "vaapi-copy");
        const int64_t start_ms = ValueInt(args, "startMs", 0);
        const double volume = ValueDouble(args, "volume", 1.0);
        const double speed = ValueDouble(args, "speed", 1.0);
        const bool loop = ValueBool(args, "loop", false);

        gApi.set_option_string(player->mpv, "vo", "libmpv");
        gApi.set_option_string(player->mpv, "no-terminal", "yes");
        gApi.set_option_string(player->mpv, "osc", "no");
        gApi.set_option_string(player->mpv, "osd-level", "0");
        gApi.set_option_string(player->mpv, "input-default-bindings", "no");
        gApi.set_option_string(player->mpv, "keep-open", "yes");
        gApi.set_option_string(player->mpv, "cache", "yes");
        gApi.set_option_string(player->mpv, "gpu-api", gpu_api);
        gApi.set_option_string(player->mpv, "hwdec", hwdec);
        gApi.set_option_string(player->mpv, "start",
                               std::to_string(start_ms / 1000.0).c_str());
        gApi.set_option_string(
            player->mpv, "volume",
            std::to_string(std::lround(volume * 100)).c_str());
        gApi.set_option_string(player->mpv, "speed",
                               std::to_string(speed).c_str());
        if (loop) gApi.set_option_string(player->mpv, "loop-file", "inf");
        player->uri = uri;
        FlValue* headers = fl_value_lookup_string(args, "headers");
        if (headers != nullptr && IS_TYPE(headers, FL_VALUE_TYPE_MAP)) {
          std::string header_fields;
          const size_t count = fl_value_get_length(headers);
          for (size_t i = 0; i < count; ++i) {
            FlValue* key = fl_value_get_map_key(headers, i);
            FlValue* val = fl_value_get_map_value(headers, i);
            if (IS_TYPE(key, FL_VALUE_TYPE_STRING) &&
                IS_TYPE(val, FL_VALUE_TYPE_STRING)) {
              if (!header_fields.empty()) header_fields += "\n";
              header_fields += std::string(fl_value_get_string(key)) + ": " +
                               fl_value_get_string(val);
            }
          }
          if (!header_fields.empty()) {
            gApi.set_option_string(player->mpv, "http-header-fields",
                                   header_fields.c_str());
          }
        }

        mpv_opengl_init_params init_params{MpvGetProcAddress, nullptr, nullptr};
        std::vector<mpv_render_param> params;
        params.push_back({kMpvRenderParamApiType,
                          const_cast<char*>("opengl")});
        params.push_back({kMpvRenderParamOpenGLInitParams, &init_params});
        // With vo=libmpv + vaapi-copy (RAM frames) no X11/Wayland display
        // interop is needed; passing it can select GLX-specific VAAPI paths
        // that crash Mesa inside Flutter's EGL raster context.
        params.push_back({0, nullptr});
        const int rc = gApi.render_context_create(&player->render_ctx,
                                                  player->mpv, params.data());
        std::fprintf(stderr, "[libmpv] render_context_create=%d ctx=%p\n", rc,
                     static_cast<void*>(player->render_ctx));
        if (rc < 0) {
          std::fprintf(stderr, "[libmpv] render_context_create failed: %d\n",
                       rc);
          gApi.terminate_destroy(player->mpv);
          player->mpv = nullptr;
          response = FL_METHOD_RESPONSE(fl_method_error_response_new(
              "RENDER_FAILED", "mpv_render_context_create", nullptr));
        } else {
          gApi.render_context_set_update_callback(player->render_ctx,
                                                  MpvRenderUpdate,
                                                  player.get());
          gApi.observe_property(player->mpv, 1, "time-pos", kMpvFormatDouble);
          gApi.observe_property(player->mpv, 2, "duration", kMpvFormatDouble);
          gApi.observe_property(player->mpv, 3, "pause", kMpvFormatFlag);
          gApi.set_wakeup_callback(player->mpv, MpvWakeup, player.get());
          const int init_rc = gApi.initialize(player->mpv);
          std::fprintf(stderr, "[libmpv] mpv_initialize=%d\n", init_rc);

          if (self->shared_texture == nullptr) {
            self->shared_texture = MPV_TEXTURE(
                g_object_new(mpv_texture_get_type(), nullptr));
            const gboolean reg_ok = fl_texture_registrar_register_texture(
                self->tex_registrar, FL_TEXTURE(self->shared_texture));
            std::fprintf(stderr, "[libmpv] register_texture=%d is_gl=%d\n",
                         reg_ok, FL_IS_TEXTURE_GL(self->shared_texture));
          }
          const int64_t id =
              fl_texture_get_id(FL_TEXTURE(self->shared_texture));
          self->players[id] = std::move(player);
          MpvPlayer* active = self->players[id].get();
          active->native_id = id;
          active->texture = self->shared_texture;
          active->texture_id = id;
          self->shared_texture->player = active;
          active->event_thread = std::thread(MpvEventLoop, active);
          if (!active->uri.empty()) {
            const char* load_args[] = {"loadfile", active->uri.c_str(),
                                       "replace", nullptr};
            const int load_rc =
                gApi.command_async(active->mpv, 0, load_args);
            std::fprintf(stderr, "[libmpv] loadfile rc=%d uri=%s\n", load_rc,
                         active->uri.c_str());
            MpvRenderUpdate(active);
            // Mark frames available on the GTK main thread so Flutter's
            // FlTextureGL.populate() is reliably invoked on the raster thread.
            active->frame_timer = g_timeout_add(
                33,
                [](gpointer data) -> gboolean {
                  MpvPlayer* p = static_cast<MpvPlayer*>(data);
                  if (p->stopped.load()) return G_SOURCE_REMOVE;
                  MpvRenderUpdate(p);
                  return G_SOURCE_CONTINUE;
                },
                active);
          }
          response = FL_METHOD_RESPONSE(
              fl_method_success_response_new(fl_value_new_int(id)));
        }
      }
    }
  } else {
    const int64_t id = ValueInt(args, "playerId");
    auto it = self->players.find(id);
    MpvPlayer* player =
        it != self->players.end() ? it->second.get() : nullptr;
    if (player == nullptr || player->mpv == nullptr) {
      response = FL_METHOD_RESPONSE(fl_method_not_implemented_response_new());
    } else if (std::strcmp(method, "dispose") == 0) {
      if (self->shared_texture != nullptr &&
          self->shared_texture->player == player) {
        self->shared_texture->player = nullptr;
      }
      DestroyPlayer(player);
      self->players.erase(it);
      response =
          FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (std::strcmp(method, "play") == 0) {
      gApi.set_property_string(player->mpv, "pause", "no");
      response =
          FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (std::strcmp(method, "pause") == 0) {
      gApi.set_property_string(player->mpv, "pause", "yes");
      response =
          FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (std::strcmp(method, "setLooping") == 0) {
      gApi.set_property_string(player->mpv, "loop-file",
                               ValueBool(args, "looping") ? "inf" : "no");
      response =
          FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (std::strcmp(method, "setVolume") == 0) {
      const double volume = ValueDouble(args, "volume", 1.0);
      gApi.set_property_string(
          player->mpv, "volume",
          std::to_string(std::lround(volume * 100)).c_str());
      response =
          FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (std::strcmp(method, "setPlaybackSpeed") == 0) {
      gApi.set_property_string(
          player->mpv, "speed",
          std::to_string(ValueDouble(args, "speed", 1.0)).c_str());
      response =
          FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (std::strcmp(method, "seekTo") == 0) {
      const double seconds = ValueDouble(args, "positionMs", 0.0) / 1000.0;
      const std::string seconds_str = std::to_string(seconds);
      const char* seek_args[] = {"seek", seconds_str.c_str(), "absolute",
                                 nullptr};
      gApi.command_async(player->mpv, 0, seek_args);
      response =
          FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else if (std::strcmp(method, "getPosition") == 0) {
      const int64_t ms = static_cast<int64_t>(
          std::max(0.0, GetDoubleProp(player->mpv, "time-pos")) * 1000);
      response = FL_METHOD_RESPONSE(
          fl_method_success_response_new(fl_value_new_int(ms)));
    } else if (std::strcmp(method, "setProperty") == 0) {
      gApi.set_property_string(player->mpv, ValueString(args, "name"),
                               ValueString(args, "value"));
      response =
          FL_METHOD_RESPONSE(fl_method_success_response_new(nullptr));
    } else {
      response = FL_METHOD_RESPONSE(fl_method_not_implemented_response_new());
    }
  }
  fl_method_call_respond(method_call, response, nullptr);
}

static void mpv_plugin_dispose(GObject* object) {
  MpvPlugin* self = FL_MPV_PLUGIN(object);
  for (auto& entry : self->players) DestroyPlayer(entry.second.get());
  self->players.clear();
  self->players.~unordered_map();
  if (self->shared_texture != nullptr) {
    if (self->tex_registrar != nullptr) {
      fl_texture_registrar_unregister_texture(
          self->tex_registrar, FL_TEXTURE(self->shared_texture));
    }
    g_object_unref(self->shared_texture);
    self->shared_texture = nullptr;
  }
  G_OBJECT_CLASS(mpv_plugin_parent_class)->dispose(object);
}

static void mpv_plugin_class_init(MpvPluginClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = mpv_plugin_dispose;
}

static void mpv_plugin_init(MpvPlugin* self) {
  self->tex_registrar = nullptr;
  self->event_channel = nullptr;
  self->shared_texture = nullptr;
  // GObject allocates zeroed memory without invoking C++ constructors.
  new (&self->players)
      std::unordered_map<int64_t, std::unique_ptr<MpvPlayer>>();
}

static void method_call_cb(FlMethodChannel* channel, FlMethodCall* method_call,
                           gpointer user_data) {
  mpv_plugin_handle_method_call(FL_MPV_PLUGIN(user_data), method_call);
}

static FlMethodErrorResponse* event_listen_cb(FlEventChannel* channel,
                                              FlValue* args,
                                              gpointer user_data) {
  (void)channel;
  (void)args;
  (void)user_data;
  gEventListening.store(true);
  std::fprintf(stderr, "[libmpv] event stream listening\n");
  return nullptr;
}

static FlMethodErrorResponse* event_cancel_cb(FlEventChannel* channel,
                                              FlValue* args,
                                              gpointer user_data) {
  (void)channel;
  (void)args;
  (void)user_data;
  gEventListening.store(false);
  return nullptr;
}

void libmpv_player_plugin_register_with_registrar(
    FlPluginRegistrar* registrar) {
  if (!gApi.Init()) return;
  g_autoptr(MpvPlugin) plugin = MPV_PLUGIN(
      g_object_new(mpv_plugin_get_type(), nullptr));
  plugin->tex_registrar = fl_plugin_registrar_get_texture_registrar(registrar);
  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  FlBinaryMessenger* messenger = fl_plugin_registrar_get_messenger(registrar);
  FlMethodChannel* channel = fl_method_channel_new(
      messenger, "misa/libmpv", FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(channel, method_call_cb,
                                            g_object_ref(plugin),
                                            g_object_unref);
  plugin->event_channel = fl_event_channel_new(
      messenger, "misa/libmpv/events", FL_METHOD_CODEC(codec));
  fl_event_channel_set_stream_handlers(
      plugin->event_channel, event_listen_cb, event_cancel_cb, nullptr, nullptr);
  std::fprintf(stderr, "[libmpv] plugin registered\n");
}
