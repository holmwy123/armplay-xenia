// Xenia Canary (the Xbox 360 emulator) as a libretro core, made for ArmPlay. Built from Xeo's Android tree of Xenia.
// Released under the BSD license, like Xenia.
//
// Xenia runs on its own threads. Its "UI thread" (where the window and the presenter live) is a thread of this core: Xenia paints
// the Xbox's picture with Vulkan into a window that belongs to an AImageReader, and each retro_run draws the newest buffer into the
// frontend's GLES framebuffer (the same path as ArmPlay's Eden and xemu cores). Controllers, rumble and sound come and go through
// the frontend: an input driver and an audio driver of this core's own. No save states (Xenia has none).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <dlfcn.h>

#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include "xenia/apu/audio_driver.h"
#include "xenia/apu/audio_system.h"
#include "xenia/apu/conversion.h"
#include "xenia/base/cvar.h"
#include "xenia/base/main_android.h"
#include "xenia/base/threading.h"
#include "xenia/config.h"
#include "xenia/emulator.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/gpu/vulkan/vulkan_graphics_system.h"
#include "xenia/hid/input_driver.h"
#include "xenia/ui/file_picker.h"
#include "xenia/ui/menu_item.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/surface_android.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"

#include "libretro.h"

// (defined by Xenia's app, which this core leaves out)
DEFINE_path(storage_root, "", "Root path for persistent internal data storage.", "Storage");

#define ALOG(...) __android_log_print(ANDROID_LOG_INFO, "ArmPlayXenia", __VA_ARGS__)

namespace {

retro_environment_t env_cb;
retro_video_refresh_t video_cb;
retro_audio_sample_batch_t audio_batch_cb;
retro_input_poll_t input_poll_cb;
retro_input_state_t input_state_cb;
retro_hw_render_callback hw_render{};
retro_rumble_interface rumble_if{};

std::string system_dir, xenia_dir, status_path, status_note;
constexpr uint32_t kW = 1280, kH = 720;
AImageReader *reader = nullptr;
ANativeWindow *window_surface = nullptr;
std::mutex reader_mutex;
std::atomic<int64_t> last_run_ms{0};
std::atomic<bool> paused{false};

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------- controllers and rumble, shared with Xenia's threads

std::atomic<uint16_t> pad_buttons[4];
std::atomic<uint8_t> pad_lt[4], pad_rt[4];
std::atomic<int16_t> pad_axis[4][4];
std::atomic<uint16_t> rumble_l[4], rumble_r[4];
std::atomic<uint32_t> packet[4];
int num_players = 1;

// ---------------------------------------------------------------- sound queue: Xenia's frames in, retro_run pulls 800 stereo frames

std::mutex sound_mutex;
std::deque<int16_t> sound;          // interleaved L R
xe::threading::Semaphore *sound_semaphore = nullptr;
std::deque<size_t> frame_left;      // samples of each queued Xenia frame not yet played; given back once played

uint64_t images_taken = 0, frames_drawn = 0, run_calls = 0, paints = 0;

// Xenia's log (it only goes to Logcat on Android): also into <Xenia>/log.txt, so ArmPlay can show why something failed
std::mutex log_mutex;
FILE *log_file = nullptr;
std::string LogTail(size_t lines) {
    std::lock_guard<std::mutex> lock(log_mutex);
    if (log_file) std::fflush(log_file);
    FILE *f = std::fopen((std::filesystem::path(xenia_dir) / "log.txt").c_str(), "r");
    if (!f) return {};
    std::deque<std::string> last;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), f)) { last.emplace_back(buf); if (last.size() > lines) last.pop_front(); }
    std::fclose(f);
    std::string out;
    for (auto &l : last) out += "  " + l;
    return out;
}

void WriteStatus(const char *note = nullptr) {
    if (status_path.empty()) return;
    FILE *f = std::fopen(status_path.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "window %ux%u, paints %llu, images taken %llu, drawn %llu, retro_run %llu, paused %d\n", kW, kH,
                 (unsigned long long)paints, (unsigned long long)images_taken, (unsigned long long)frames_drawn,
                 (unsigned long long)run_calls, paused ? 1 : 0);
    if (!status_note.empty()) std::fprintf(f, "%s\n", status_note.c_str());
    if (note) std::fprintf(f, "%s\n", note);
    std::fclose(f);
}

} // namespace

namespace xe {
namespace ui {

// ---------------------------------------------------------------- the UI thread: a thread of this core

class ArmPlayAppContext final : public WindowedAppContext {
 public:
  ArmPlayAppContext() = default;          // (made on the UI thread: that thread becomes Xenia's UI thread)
  void Loop(std::function<void()> on_tick) {
    while (true) {
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(4), [this] { return pending_ || quit_; });
        pending_ = false;
        if (quit_) break;
      }
      ExecutePendingFunctionsFromUIThread();
      on_tick();
    }
  }
  void Wake() {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_ = true;
    cv_.notify_one();
  }
  void Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    quit_ = true;
    cv_.notify_one();
  }

 protected:
  void NotifyUILoopOfPendingFunctions() override { Wake(); }
  void PlatformQuitFromUIThread() override { Stop(); }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool pending_ = false, quit_ = false;
};

class ArmPlayWindow final : public Window {
 public:
  ArmPlayWindow(WindowedAppContext &ctx, std::string_view title, uint32_t w, uint32_t h) : Window(ctx, title, w, h) {}
  ~ArmPlayWindow() override { EnterDestructor(); }
  void Paint() {
    if (paint_requested_.exchange(false)) { paints++; OnPaint(true); }
  }
  std::atomic<bool> paint_requested_{true};

 protected:
  bool OpenImpl() override {
    WindowDestructionReceiver destruction_receiver(this);
    OnActualSizeUpdate(kW, kH, WindowResizeAction::kManual, destruction_receiver);
    return true;
  }
  void RequestCloseImpl() override {
    WindowDestructionReceiver destruction_receiver(this);
    OnBeforeClose(destruction_receiver);
    if (destruction_receiver.IsWindowDestroyed()) return;
    OnAfterClose();
  }
  std::unique_ptr<Surface> CreateSurfaceImpl(Surface::TypeFlags allowed_types) override {
    if ((allowed_types & Surface::kTypeFlag_AndroidNativeWindow) && window_surface)
      return std::make_unique<AndroidNativeWindowSurface>(window_surface);
    return nullptr;
  }
  void RequestPaintImpl() override {
    paint_requested_ = true;
    static_cast<ArmPlayAppContext &>(app_context()).Wake();
  }
};

std::unique_ptr<Window> Window::Create(WindowedAppContext &app_context, const std::string_view title,
                                       uint32_t desired_logical_width, uint32_t desired_logical_height) {
  return std::make_unique<ArmPlayWindow>(app_context, title, desired_logical_width, desired_logical_height);
}

// No file picker in a game screen: anything asking for one gets "cancelled"
class ArmPlayFilePicker final : public FilePicker {
 public:
  bool Show(Window *) override { return false; }
};
std::unique_ptr<FilePicker> FilePicker::Create() { return std::make_unique<ArmPlayFilePicker>(); }

class ArmPlayMenuItem final : public MenuItem {
 public:
  ArmPlayMenuItem(Type type, const std::string &text, const std::string &hotkey, std::function<void()> callback)
      : MenuItem(type, text, hotkey, callback) {}
};
std::unique_ptr<MenuItem> MenuItem::Create(Type type, const std::string &text, const std::string &hotkey,
                                           std::function<void()> callback) {
  return std::make_unique<ArmPlayMenuItem>(type, text, hotkey, callback);
}

}  // namespace ui

// ---------------------------------------------------------------- sound through the frontend

namespace apu {

class ArmPlayAudioDriver final : public AudioDriver {
 public:
  ArmPlayAudioDriver(xe::threading::Semaphore *semaphore, uint32_t channels, bool convert)
      : semaphore_(semaphore), channels_(channels), convert_(convert) {}
  bool Initialize() override { return true; }
  void Shutdown() override {}
  void SubmitFrame(float *frame) override {
    // 6 channels x 256 samples, big-endian, one channel after another (or 2 x 768 interleaved): to 16-bit stereo
    const uint32_t samples = channels_ == 6 ? 256 : 768;
    float stereo[768 * 2];
    if (convert_ && channels_ == 6) {
      xe::apu::conversion::sequential_6_BE_to_interleaved_2_LE(stereo, frame, samples);
    } else {
      std::memcpy(stereo, frame, sizeof(float) * samples * 2);
    }
    std::lock_guard<std::mutex> lock(sound_mutex);
    for (uint32_t i = 0; i < samples * 2; i++)
      sound.push_back(int16_t(std::clamp(stereo[i] * volume_, -1.0f, 1.0f) * 32767.0f));
    frame_left.push_back(samples * 2);
    sound_semaphore = semaphore_;
  }
  void Pause() override {}
  void Resume() override {}
  void SetVolume(float volume) override { volume_ = volume; }

 private:
  xe::threading::Semaphore *semaphore_;
  uint32_t channels_;
  bool convert_;
  float volume_ = 1.0f;
};

class ArmPlayAudioSystem final : public AudioSystem {
 public:
  explicit ArmPlayAudioSystem(cpu::Processor *processor) : AudioSystem(processor) {}
  std::string name() const override { return "ArmPlay"; }
  AudioDriver *CreateDriver(xe::threading::Semaphore *semaphore, uint32_t frequency, uint32_t channels,
                            bool need_format_conversion) override {
    return new ArmPlayAudioDriver(semaphore, channels, need_format_conversion);
  }

 protected:
  X_STATUS CreateDriver(size_t index, xe::threading::Semaphore *semaphore, AudioDriver **out_driver) override {
    *out_driver = new ArmPlayAudioDriver(semaphore, 6, true);
    return X_STATUS_SUCCESS;
  }
  void DestroyDriver(AudioDriver *driver) override { delete driver; }
};

}  // namespace apu

// ---------------------------------------------------------------- controllers through the frontend

namespace hid {

class ArmPlayInputDriver final : public InputDriver {
 public:
  ArmPlayInputDriver(ui::Window *window, size_t z) : InputDriver(window, z) {}
  X_STATUS Setup() override { return X_STATUS_SUCCESS; }
  X_RESULT GetCapabilities(uint32_t user_index, uint32_t flags, X_INPUT_CAPABILITIES *out_caps) override {
    if (user_index >= uint32_t(num_players) || !out_caps) return X_ERROR_DEVICE_NOT_CONNECTED;
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->type = 0x01;          // gamepad
    out_caps->sub_type = 0x01;
    out_caps->flags = 0;
    out_caps->gamepad.buttons = 0xF3FF;
    out_caps->gamepad.left_trigger = 0xFF;
    out_caps->gamepad.right_trigger = 0xFF;
    out_caps->gamepad.thumb_lx = int16_t(0xFFFF);
    out_caps->gamepad.thumb_ly = int16_t(0xFFFF);
    out_caps->gamepad.thumb_rx = int16_t(0xFFFF);
    out_caps->gamepad.thumb_ry = int16_t(0xFFFF);
    out_caps->vibration.left_motor_speed = 0xFFFF;
    out_caps->vibration.right_motor_speed = 0xFFFF;
    return X_ERROR_SUCCESS;
  }
  X_RESULT GetState(uint32_t user_index, X_INPUT_STATE *out_state) override {
    if (user_index >= uint32_t(num_players)) return X_ERROR_DEVICE_NOT_CONNECTED;
    if (!out_state) return X_ERROR_SUCCESS;
    out_state->packet_number = packet[user_index].load();
    out_state->gamepad.buttons = pad_buttons[user_index].load();
    out_state->gamepad.left_trigger = pad_lt[user_index].load();
    out_state->gamepad.right_trigger = pad_rt[user_index].load();
    out_state->gamepad.thumb_lx = pad_axis[user_index][0].load();
    out_state->gamepad.thumb_ly = pad_axis[user_index][1].load();
    out_state->gamepad.thumb_rx = pad_axis[user_index][2].load();
    out_state->gamepad.thumb_ry = pad_axis[user_index][3].load();
    return X_ERROR_SUCCESS;
  }
  X_RESULT SetState(uint32_t user_index, X_INPUT_VIBRATION *vibration) override {
    if (user_index >= uint32_t(num_players)) return X_ERROR_DEVICE_NOT_CONNECTED;
    if (vibration) {
      rumble_l[user_index] = vibration->left_motor_speed;
      rumble_r[user_index] = vibration->right_motor_speed;
    }
    return X_ERROR_SUCCESS;
  }
  X_RESULT GetKeystroke(uint32_t, uint32_t, X_INPUT_KEYSTROKE *) override { return X_ERROR_EMPTY; }
  InputType GetInputType() const override { return InputType::Controller; }
};

}  // namespace hid
}  // namespace xe

namespace {

std::unique_ptr<xe::Emulator> emulator;
std::unique_ptr<xe::ui::ArmPlayAppContext> app_context;
std::unique_ptr<xe::ui::ArmPlayWindow> window;
std::thread ui_thread, emu_thread, drain_thread;
std::atomic<bool> drain_stop{false};
std::string game_path;

// ---------------------------------------------------------------- GLES: the newest frame from the image reader

GLuint prog = 0, vbo = 0, vao = 0, tex = 0;
EGLImageKHR egl_image = EGL_NO_IMAGE_KHR;
AImage *held = nullptr;
PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC pGetNativeClientBuffer = nullptr;
PFNEGLCREATEIMAGEKHRPROC pCreateImage = nullptr;
PFNEGLDESTROYIMAGEKHRPROC pDestroyImage = nullptr;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC pImageTargetTexture = nullptr;

const char *kVs = R"(#version 300 es
layout(location = 0) in vec2 pos;
out vec2 uv;
void main() {
    uv = vec2((pos.x + 1.0) * 0.5, (1.0 - pos.y) * 0.5);
    gl_Position = vec4(pos, 0.0, 1.0);
})";
const char *kFs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
uniform samplerExternalOES img;
in vec2 uv;
out vec4 color;
void main() { color = vec4(texture(img, uv).rgb, 1.0); })";

GLuint Compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    return s;
}

void ContextReset() {
    pGetNativeClientBuffer = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    pCreateImage = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    pDestroyImage = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    pImageTargetTexture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    prog = glCreateProgram();
    GLuint vs = Compile(GL_VERTEX_SHADER, kVs), fs = Compile(GL_FRAGMENT_SHADER, kFs);
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glGenBuffers(1, &vbo);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);          // (the frontend draws from its own memory: nothing of ours may stay bound)
    glGenTextures(1, &tex);
}

void DropImage() {
    if (egl_image != EGL_NO_IMAGE_KHR && pDestroyImage) pDestroyImage(eglGetCurrentDisplay(), egl_image);
    egl_image = EGL_NO_IMAGE_KHR;
    if (held) { AImage_delete(held); held = nullptr; }
}

void ContextDestroy() {
    DropImage();
    if (tex) glDeleteTextures(1, &tex);
    if (vbo) glDeleteBuffers(1, &vbo);
    if (vao) glDeleteVertexArrays(1, &vao);
    if (prog) glDeleteProgram(prog);
    tex = vbo = vao = prog = 0;
}

void TakeNewestFrame() {
    if (!reader || !pGetNativeClientBuffer || !pCreateImage || !pImageTargetTexture) return;
    AImage *img = nullptr;
    std::scoped_lock lock(reader_mutex);
    if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK || !img) return;
    AHardwareBuffer *ahb = nullptr;
    if (AImage_getHardwareBuffer(img, &ahb) != AMEDIA_OK || !ahb) { AImage_delete(img); return; }
    images_taken++;
    const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR image = pCreateImage(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, pGetNativeClientBuffer(ahb), attrs);
    if (image == EGL_NO_IMAGE_KHR) { AImage_delete(img); return; }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    pImageTargetTexture(GL_TEXTURE_EXTERNAL_OES, image);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    DropImage();
    egl_image = image;
    held = img;
}

void Present() {
    TakeNewestFrame();
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(hw_render.get_current_framebuffer()));
    glViewport(0, 0, kW, kH);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (held && prog) {
        glUseProgram(prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
        glUniform1i(glGetUniformLocation(prog, "img"), 0);
        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindVertexArray(0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        glUseProgram(0);
        frames_drawn++;
    }
    video_cb(RETRO_HW_FRAME_BUFFER_VALID, kW, kH, 0);
}

// While retro_run isn't coming (pause menu, closing) Xenia's frames are taken and given back, and the emulator pauses
void DrainLoop() {
    while (!drain_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
        if (NowMs() - last_run_ms.load() < 100) continue;
        {
            std::scoped_lock lock(reader_mutex);
            AImage *img = nullptr;
            while (reader && AImageReader_acquireNextImage(reader, &img) == AMEDIA_OK && img) { AImage_delete(img); img = nullptr; }
        }
        if (emulator && !paused && NowMs() - last_run_ms.load() > 300) { paused = true; emulator->Pause(); }
    }
}

const char *GetVar(const char *key) {
    retro_variable v{key, nullptr};
    if (env_cb && env_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &v) && v.value) return v.value;
    return nullptr;
}

int32_t AndroidApiLevel() {
    char v[PROP_VALUE_MAX] = {};
    __system_property_get("ro.build.version.sdk", v);
    return std::atoi(v);
}

} // namespace

extern "C" {

extern "C" __attribute__((visibility("default"))) int __android_log_write(int prio, const char *tag, const char *text) {
    using Real = int (*)(int, const char *, const char *);
    static Real real = reinterpret_cast<Real>(dlsym(RTLD_NEXT, "__android_log_write"));
    if (text) {
        std::lock_guard<std::mutex> lock(log_mutex);
        if (log_file) {
            std::fputs(text, log_file);
            size_t n = std::strlen(text);
            if (!n || text[n - 1] != '\n') std::fputc('\n', log_file);
        }
    }
    return real ? real(prio, tag, text) : 0;
}

RETRO_API unsigned retro_api_version() { return RETRO_API_VERSION; }

RETRO_API void retro_set_environment(retro_environment_t cb) {
    env_cb = cb;
    static const retro_variable vars[] = {
        {"xenia_players", "Players; 1|2|3|4"},
        {nullptr, nullptr},
    };
    cb(RETRO_ENVIRONMENT_SET_VARIABLES, (void *)vars);
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t) {}
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

RETRO_API void retro_get_system_info(retro_system_info *info) {
    std::memset(info, 0, sizeof(*info));
    info->library_name = "Xenia";
    info->library_version = "armplay";
    info->valid_extensions = "iso|xex|zar|god";
    info->need_fullpath = true;
    info->block_extract = true;
}

RETRO_API void retro_get_system_av_info(retro_system_av_info *info) {
    std::memset(info, 0, sizeof(*info));
    info->geometry.base_width = kW;
    info->geometry.base_height = kH;
    info->geometry.max_width = kW;
    info->geometry.max_height = kH;
    info->geometry.aspect_ratio = 16.0f / 9.0f;
    info->timing.fps = 60.0;
    info->timing.sample_rate = 48000.0;
}

RETRO_API void retro_init() {
    const char *dir = nullptr;
    if (env_cb && env_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) && dir) system_dir = dir;
    xenia_dir = (std::filesystem::path(system_dir) / "Xenia").string();
    std::error_code ec;
    std::filesystem::create_directories(xenia_dir, ec);
    status_path = (std::filesystem::path(xenia_dir) / "armplay.txt").string();
    std::lock_guard<std::mutex> lock(log_mutex);
    if (!log_file) log_file = std::fopen((std::filesystem::path(xenia_dir) / "log.txt").c_str(), "w");
}

RETRO_API void retro_deinit() {}

RETRO_API bool retro_load_game(const retro_game_info *game) {
    if (!game || !game->path) return false;
    game_path = game->path;
    const char *np = GetVar("xenia_players");
    num_players = np ? std::clamp(std::atoi(np), 1, 4) : 1;

    hw_render.context_type = RETRO_HW_CONTEXT_OPENGLES3;
    hw_render.version_major = 3;
    hw_render.context_reset = ContextReset;
    hw_render.context_destroy = ContextDestroy;
    hw_render.bottom_left_origin = true;
    if (!env_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw_render)) return false;
    env_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble_if);

    if (AImageReader_newWithUsage(kW, kH, AIMAGE_FORMAT_RGBA_8888,
                                  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT, 4, &reader) != AMEDIA_OK)
        return false;
    AImageReader_getWindow(reader, &window_surface);

    // Xenia's own setup, without Java (logging, threads, memory)
    xe::InitializeAndroidAppFromMainThread(AndroidApiLevel(), nullptr, nullptr, nullptr);
    const std::filesystem::path storage = xenia_dir;
    cvars::storage_root = storage;
    config::SetupConfig(storage);

    emulator = std::make_unique<xe::Emulator>("", storage, storage / "content", storage / "cache_host");

    // The UI thread: the app context, the window and the presenter live there; it paints when Xenia asks
    std::mutex started_mutex;
    std::condition_variable started_cv;
    bool started = false;
    ui_thread = std::thread([&] {
        app_context = std::make_unique<xe::ui::ArmPlayAppContext>();
        window = std::make_unique<xe::ui::ArmPlayWindow>(*app_context, "Xenia", kW, kH);
        window->Open();
        {
            std::lock_guard<std::mutex> lock(started_mutex);
            started = true;
            started_cv.notify_one();
        }
        app_context->Loop([] { if (window) window->Paint(); });
    });
    {
        std::unique_lock<std::mutex> lock(started_mutex);
        started_cv.wait(lock, [&] { return started; });
    }

    // The emulator thread: setup, then the game
    emu_thread = std::thread([] {
        xe::X_STATUS result = emulator->Setup(
            window.get(), nullptr, true,
            [](xe::cpu::Processor *processor) -> std::unique_ptr<xe::apu::AudioSystem> {
                return std::make_unique<xe::apu::ArmPlayAudioSystem>(processor);
            },
            []() -> std::unique_ptr<xe::gpu::GraphicsSystem> { return std::make_unique<xe::gpu::vulkan::VulkanGraphicsSystem>(); },
            [](xe::ui::Window *w) {
                std::vector<std::unique_ptr<xe::hid::InputDriver>> drivers;
                drivers.emplace_back(std::make_unique<xe::hid::ArmPlayInputDriver>(w, 0));
                return drivers;
            });
        if (XFAILED(result)) {
            char hex[16]; std::snprintf(hex, sizeof(hex), "%08X", unsigned(result));
            WriteStatus(("Xenia setup failed: " + std::string(hex) + "\nXenia's log, last lines:\n" + LogTail(25)).c_str());
            return;
        }
        app_context->CallInUIThreadSynchronous([] {
            if (auto *presenter = emulator->graphics_system()->presenter()) window->SetPresenter(presenter);
        });
        result = emulator->LaunchPath(game_path);
        if (XFAILED(result)) {
            char hex[16]; std::snprintf(hex, sizeof(hex), "%08X", unsigned(result));
            WriteStatus(("launch failed: " + std::string(hex) + "\nXenia's log, last lines:\n" + LogTail(25)).c_str());
        } else WriteStatus("launched");
        emulator->WaitUntilExit();
    });

    last_run_ms = NowMs();
    drain_stop = false;
    drain_thread = std::thread(DrainLoop);
    WriteStatus("starting");
    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const retro_game_info *, size_t) { return false; }

RETRO_API void retro_unload_game() {
    WriteStatus("closing");
    config::SaveConfig();
    // Like Xenia's own app: it doesn't shut down cleanly yet, so the game's process ends here
    _exit(0);
}

RETRO_API void retro_run() {
    last_run_ms = NowMs();
    run_calls++;
    if (paused.exchange(false) && emulator) emulator->Resume();
    if (input_poll_cb) input_poll_cb();

    static const struct { unsigned retro; uint16_t mask; } kMap[] = {
        {RETRO_DEVICE_ID_JOYPAD_B, 0x1000},     {RETRO_DEVICE_ID_JOYPAD_A, 0x2000},     {RETRO_DEVICE_ID_JOYPAD_Y, 0x4000},
        {RETRO_DEVICE_ID_JOYPAD_X, 0x8000},     {RETRO_DEVICE_ID_JOYPAD_UP, 0x0001},    {RETRO_DEVICE_ID_JOYPAD_DOWN, 0x0002},
        {RETRO_DEVICE_ID_JOYPAD_LEFT, 0x0004},  {RETRO_DEVICE_ID_JOYPAD_RIGHT, 0x0008}, {RETRO_DEVICE_ID_JOYPAD_START, 0x0010},
        {RETRO_DEVICE_ID_JOYPAD_SELECT, 0x0020}, {RETRO_DEVICE_ID_JOYPAD_L3, 0x0040},   {RETRO_DEVICE_ID_JOYPAD_R3, 0x0080},
        {RETRO_DEVICE_ID_JOYPAD_L, 0x0100},     {RETRO_DEVICE_ID_JOYPAD_R, 0x0200},
    };
    for (int p = 0; p < num_players && input_state_cb; p++) {
        uint16_t b = 0;
        for (const auto &m : kMap)
            if (input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, m.retro)) b |= m.mask;
        auto analog = [&](unsigned idx, unsigned id) { return int(input_state_cb(p, RETRO_DEVICE_ANALOG, idx, id)); };
        const int16_t ax[4] = {int16_t(analog(RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X)),
                               int16_t(-1 - analog(RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y)),
                               int16_t(analog(RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X)),
                               int16_t(-1 - analog(RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y))};
        const uint8_t lt = input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2) ? 255 : 0;
        const uint8_t rt = input_state_cb(p, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2) ? 255 : 0;
        bool changed = b != pad_buttons[p] || lt != pad_lt[p] || rt != pad_rt[p];
        for (int i = 0; i < 4; i++) changed |= ax[i] != pad_axis[p][i];
        pad_buttons[p] = b;
        pad_lt[p] = lt;
        pad_rt[p] = rt;
        for (int i = 0; i < 4; i++) pad_axis[p][i] = ax[i];
        if (changed) packet[p]++;
        if (rumble_if.set_rumble_state) {
            rumble_if.set_rumble_state(p, RETRO_RUMBLE_STRONG, rumble_l[p]);
            rumble_if.set_rumble_state(p, RETRO_RUMBLE_WEAK, rumble_r[p]);
        }
    }

    Present();

    // Sound: one 60 Hz frame (800 stereo samples); each Xenia frame used up is given back to it, which paces its audio
    if (audio_batch_cb) {
        static int16_t out[800 * 2];
        size_t got = 0, released = 0;
        {
            std::lock_guard<std::mutex> lock(sound_mutex);
            got = std::min<size_t>(sound.size(), 800 * 2);
            for (size_t i = 0; i < got; i++) { out[i] = sound.front(); sound.pop_front(); }
            size_t used = got;
            while (used && !frame_left.empty()) {
                const size_t take = std::min(used, frame_left.front());
                frame_left.front() -= take;
                used -= take;
                if (frame_left.front() == 0) { frame_left.pop_front(); released++; }
            }
        }
        if (released && sound_semaphore) sound_semaphore->Release(int(released), nullptr);
        std::memset(out + got, 0, (800 * 2 - got) * sizeof(int16_t));
        audio_batch_cb(out, 800);
    }
    if (run_calls % 300 == 0) WriteStatus();
}

RETRO_API void retro_reset() {}
RETRO_API void retro_set_controller_port_device(unsigned, unsigned) {}
RETRO_API size_t retro_serialize_size() { return 0; }
RETRO_API bool retro_serialize(void *, size_t) { return false; }
RETRO_API bool retro_unserialize(const void *, size_t) { return false; }
RETRO_API void retro_cheat_reset() {}
RETRO_API void retro_cheat_set(unsigned, bool, const char *) {}
RETRO_API unsigned retro_get_region() { return RETRO_REGION_NTSC; }
RETRO_API void *retro_get_memory_data(unsigned) { return nullptr; }
RETRO_API size_t retro_get_memory_size(unsigned) { return 0; }

} // extern "C"
