#include "audio.h"

#include <dlfcn.h>
#include <pulse/pulseaudio.h>

#include <cstdlib>
#include <cstring>
#include <mutex>

#include "app.h"

namespace audio {

namespace {

// Every libpulse function used, looked up at run time so the program doesn't need the library to start.
#define PULSE_FUNCTIONS(X)                                                                                            \
  X(pa_threaded_mainloop_new) X(pa_threaded_mainloop_free) X(pa_threaded_mainloop_start) X(pa_threaded_mainloop_stop) \
  X(pa_threaded_mainloop_lock) X(pa_threaded_mainloop_unlock) X(pa_threaded_mainloop_get_api)                         \
  X(pa_context_new) X(pa_context_connect) X(pa_context_disconnect) X(pa_context_unref) X(pa_context_get_state)        \
  X(pa_context_set_state_callback) X(pa_context_get_source_info_list) X(pa_context_set_subscribe_callback)            \
  X(pa_context_subscribe) X(pa_context_errno) X(pa_operation_unref) X(pa_proplist_gets) X(pa_stream_new)              \
  X(pa_stream_connect_record) X(pa_stream_connect_playback) X(pa_stream_peek) X(pa_stream_drop) X(pa_stream_write)    \
  X(pa_stream_disconnect) X(pa_stream_unref) X(pa_stream_set_read_callback) X(pa_stream_set_state_callback)           \
  X(pa_stream_get_state) X(pa_stream_get_latency) X(pa_stream_flush) X(pa_usec_to_bytes) X(pa_strerror)

struct Pulse {
  void* lib = nullptr;
#define DECLARE(name) decltype(&::name) name = nullptr;
  PULSE_FUNCTIONS(DECLARE)
#undef DECLARE
  bool load(std::string* why) {
    if (lib) return true;
    lib = dlopen("libpulse.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
      *why = "no PulseAudio library on this system";
      return false;
    }
#define LOOKUP(name)                                                  \
  name = reinterpret_cast<decltype(name)>(dlsym(lib, #name));       \
  if (!name) {                                                      \
    *why = std::string("PulseAudio library has no ") + #name;       \
    return false;                                                   \
  }
    PULSE_FUNCTIONS(LOOKUP)
#undef LOOKUP
    return true;
  }
};

Pulse pa;

// "0x534d" or "534d" -> 0x534d.
long hexProp(pa_proplist* p, const char* key) {
  const char* v = pa.pa_proplist_gets(p, key);
  if (!v || !*v) return -1;
  return strtol(v, nullptr, 16);
}

}  // namespace

struct Loop::Impl {
  pa_threaded_mainloop* loop = nullptr;
  pa_context* ctx = nullptr;
  pa_stream *rec = nullptr, *play = nullptr;
  bool ready = false, wanted = false;
  uint16_t vid = 0, pid = 0;
  std::string hint, source;
  uint32_t sourceIndex = PA_INVALID_INDEX;
  pa_sample_spec spec{};
  pa_channel_map map{};
  uint64_t chunks = 0;

  mutable std::mutex m;
  std::string statusText = "Sound: off";

  void say(const std::string& s) {
    {
      std::lock_guard<std::mutex> l(m);
      if (s == statusText) return;
      statusText = s;
    }
    app::logf("audio: %s", s.c_str());
  }

  // ---- everything below runs on the PulseAudio thread, or with its lock held

  void teardown() {
    for (pa_stream** s : {&rec, &play})
      if (*s) {
        pa.pa_stream_set_read_callback(*s, nullptr, nullptr);
        pa.pa_stream_set_state_callback(*s, nullptr, nullptr);
        pa.pa_stream_disconnect(*s);
        pa.pa_stream_unref(*s);
        *s = nullptr;
      }
    sourceIndex = PA_INVALID_INDEX;
  }

  void find() {
    if (!ready || !wanted || rec) return;
    source.clear();
    if (pa_operation* o = pa.pa_context_get_source_info_list(ctx, &Impl::onSource, this)) pa.pa_operation_unref(o);
  }

  static void onSource(pa_context*, const pa_source_info* i, int eol, void* u) {
    auto* self = static_cast<Impl*>(u);
    if (eol) {
      self->found();
      return;
    }
    if (!i || i->monitor_of_sink != PA_INVALID_INDEX || !self->source.empty()) return;
    bool match = hexProp(i->proplist, "device.vendor.id") == self->vid && hexProp(i->proplist, "device.product.id") == self->pid;
    if (!match && !self->hint.empty()) {
      const char* bus = pa.pa_proplist_gets(i->proplist, "device.bus");
      match = bus && !strcmp(bus, "usb") && i->description && strstr(i->description, self->hint.c_str());
    }
    if (!match) return;
    self->source = i->name;
    self->sourceIndex = i->index;
    self->spec = i->sample_spec;
    self->map = i->channel_map;
  }

  void found() {
    if (!wanted || rec) return;
    if (source.empty()) {
      say("Sound: the card has no sound input yet");
      return;
    }
    // The card's own format, so nothing is converted on the way.
    rec = pa.pa_stream_new(ctx, "FrameGrab: capture card", &spec, &map);
    play = pa.pa_stream_new(ctx, "FrameGrab: console sound", &spec, &map);
    if (!rec || !play) {
      say("Sound: couldn't make the streams");
      teardown();
      return;
    }
    pa.pa_stream_set_read_callback(rec, &Impl::onRead, this);
    pa.pa_stream_set_state_callback(rec, &Impl::onStreamState, this);
    pa.pa_stream_set_state_callback(play, &Impl::onStreamState, this);
    // Small pieces in (10 ms), a short steady buffer out (40 ms), so sound keeps up with the picture.
    pa_buffer_attr ra;
    ra.maxlength = uint32_t(-1);
    ra.tlength = ra.prebuf = ra.minreq = uint32_t(-1);
    ra.fragsize = uint32_t(pa.pa_usec_to_bytes(10000, &spec));
    pa_buffer_attr pb;
    pb.maxlength = uint32_t(-1);
    pb.tlength = uint32_t(pa.pa_usec_to_bytes(40000, &spec));
    pb.prebuf = uint32_t(pa.pa_usec_to_bytes(20000, &spec));
    pb.minreq = uint32_t(pa.pa_usec_to_bytes(5000, &spec));
    pb.fragsize = uint32_t(-1);
    int e1 = pa.pa_stream_connect_record(rec, source.c_str(), &ra,
                                         pa_stream_flags_t(PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_MOVE));
    int e2 = pa.pa_stream_connect_playback(
        play, nullptr, &pb,
        pa_stream_flags_t(PA_STREAM_ADJUST_LATENCY | PA_STREAM_INTERPOLATE_TIMING | PA_STREAM_AUTO_TIMING_UPDATE),
        nullptr, nullptr);
    if (e1 < 0 || e2 < 0) {
      say(std::string("Sound: couldn't start: ") + pa.pa_strerror(pa.pa_context_errno(ctx)));
      teardown();
      return;
    }
    char b[160];
    snprintf(b, sizeof b, "Sound: on (%u kHz, %u channels)", spec.rate / 1000, unsigned(spec.channels));
    say(b);
    app::logf("audio: playing %s", source.c_str());
  }

  static void onRead(pa_stream* s, size_t, void* u) {
    auto* self = static_cast<Impl*>(u);
    const void* data = nullptr;
    size_t n = 0;
    while (pa.pa_stream_peek(s, &data, &n) == 0 && n > 0) {
      if (data && self->play && pa.pa_stream_get_state(self->play) == PA_STREAM_READY) {
        // The card's clock and the headset's never agree exactly, so the buffer creeps. When it has crept well past
        // its 40 ms, start it again: one tiny gap instead of sound that slowly falls behind the picture.
        if (++self->chunks % 100 == 0) {
          pa_usec_t lat = 0;
          int neg = 0;
          if (pa.pa_stream_get_latency(self->play, &lat, &neg) == 0 && !neg && lat > 150000) {
            if (pa_operation* o = pa.pa_stream_flush(self->play, nullptr, nullptr)) pa.pa_operation_unref(o);
            app::logf("audio: delay had grown to %llu ms, reset", (unsigned long long)(lat / 1000));
          }
        }
        pa.pa_stream_write(self->play, data, n, nullptr, 0, PA_SEEK_RELATIVE);
      }
      pa.pa_stream_drop(s);
    }
  }

  static void onStreamState(pa_stream* s, void* u) {
    auto* self = static_cast<Impl*>(u);
    pa_stream_state_t st = pa.pa_stream_get_state(s);
    if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) {
      self->teardown();
      self->say("Sound: stopped");
    }
  }

  static void onContext(pa_context* c, void* u) {
    auto* self = static_cast<Impl*>(u);
    switch (pa.pa_context_get_state(c)) {
      case PA_CONTEXT_READY:
        self->ready = true;
        // Hear about inputs coming and going: a card's sound appears a moment after it's plugged in.
        pa.pa_context_set_subscribe_callback(c, &Impl::onEvent, self);
        if (pa_operation* o = pa.pa_context_subscribe(c, PA_SUBSCRIPTION_MASK_SOURCE, nullptr, nullptr)) pa.pa_operation_unref(o);
        self->find();
        break;
      case PA_CONTEXT_FAILED:
      case PA_CONTEXT_TERMINATED:
        self->ready = false;
        self->teardown();
        self->say("Sound: the sound system went away");
        break;
      default: break;
    }
  }

  static void onEvent(pa_context*, pa_subscription_event_type_t t, uint32_t idx, void* u) {
    auto* self = static_cast<Impl*>(u);
    unsigned kind = t & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
    if (kind == PA_SUBSCRIPTION_EVENT_NEW) self->find();
    if (kind == PA_SUBSCRIPTION_EVENT_REMOVE && idx == self->sourceIndex) {
      self->teardown();
      self->say("Sound: the card's sound went away");
    }
  }
};

Loop::Loop() : p(new Impl) {}

Loop::~Loop() {
  if (p->loop) {
    pa.pa_threaded_mainloop_lock(p->loop);
    p->teardown();
    if (p->ctx) {
      pa.pa_context_set_state_callback(p->ctx, nullptr, nullptr);
      pa.pa_context_disconnect(p->ctx);
      pa.pa_context_unref(p->ctx);
    }
    pa.pa_threaded_mainloop_unlock(p->loop);
    pa.pa_threaded_mainloop_stop(p->loop);
    pa.pa_threaded_mainloop_free(p->loop);
  }
  delete p;
}

void Loop::start(uint16_t vid, uint16_t pid, const std::string& nameHint) {
  std::string why;
  if (!pa.load(&why)) {
    p->say("Sound: off, " + why);
    return;
  }
  if (!p->loop) {
    p->loop = pa.pa_threaded_mainloop_new();
    p->ctx = p->loop ? pa.pa_context_new(pa.pa_threaded_mainloop_get_api(p->loop), "FrameGrab") : nullptr;
    if (!p->ctx) {
      p->say("Sound: off, couldn't reach the sound system");
      return;
    }
    pa.pa_context_set_state_callback(p->ctx, &Impl::onContext, p);
    if (pa.pa_context_connect(p->ctx, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
      p->say("Sound: off, couldn't connect to the sound system");
      return;
    }
    pa.pa_threaded_mainloop_start(p->loop);
  }
  pa.pa_threaded_mainloop_lock(p->loop);
  bool same = p->wanted && p->vid == vid && p->pid == pid && p->rec;
  if (!same) {
    p->teardown();
    p->vid = vid;
    p->pid = pid;
    p->hint = nameHint;
    p->wanted = true;
    p->say("Sound: looking for the card's sound");
    p->find();
  }
  pa.pa_threaded_mainloop_unlock(p->loop);
}

void Loop::stop() {
  if (!p->loop) return;
  pa.pa_threaded_mainloop_lock(p->loop);
  p->wanted = false;
  p->teardown();
  pa.pa_threaded_mainloop_unlock(p->loop);
  p->say("Sound: off");
}

std::string Loop::status() const {
  std::lock_guard<std::mutex> l(p->m);
  return p->statusText;
}

}  // namespace audio
