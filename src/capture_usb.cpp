// The capture card straight over USB, with no kernel driver. SteamOS on the Frame has no UVC driver (issue
// ValveSoftware/SteamOS#2859; Valve's kernel config still says "# CONFIG_MEDIA_USB_SUPPORT is not set" on
// 2026-11-26), so this is a small UVC driver of its own on top of libusb. It only does what a capture card needs: read
// the formats, agree on one (probe/commit), and stream. uvc.cpp puts the payloads back together.
//
// Things capture cards are known to get wrong are handled where they come up: a dwMaxPayloadTransferSize of 0 or
// nonsense (libuvc #282), a UVC 1.1 card that only takes the 26-byte probe, class descriptors after the endpoint
// instead of the interface, and the 16 MB usbfs limit (libuvc #326), which is why only a few transfers are in flight.
#include <libusb.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <thread>

#include "app.h"
#include "capture.h"
#include "uvc.h"

namespace cap {

namespace {

using namespace uvc;

enum : uint8_t { SET_CUR = 0x01, GET_CUR = 0x81 };
enum : uint16_t { VS_PROBE = 0x01, VS_COMMIT = 0x02 };
constexpr unsigned kTimeoutMs = 1000;

struct Layout {
  uint16_t bcdUVC = 0x0100;
  std::vector<StreamIf> streams;
};

uint32_t endpointBytes(libusb_context* ctx, const libusb_endpoint_descriptor& ep) {
  uint16_t mps = ep.wMaxPacketSize;
  uint32_t bytes = (mps & 0x7FF) * (((mps >> 11) & 3) + 1);  // USB 2 high-bandwidth: up to 3 packets a microframe
  libusb_ss_endpoint_companion_descriptor* ss = nullptr;
  if (libusb_get_ss_endpoint_companion_descriptor(ctx, &ep, &ss) == LIBUSB_SUCCESS && ss) {
    if (ss->wBytesPerInterval) bytes = ss->wBytesPerInterval;
    libusb_free_ss_endpoint_companion_descriptor(ss);
  }
  return bytes;
}

bool readLayout(libusb_context* ctx, libusb_device* dev, Layout& out) {
  libusb_config_descriptor* cfg = nullptr;
  if (libusb_get_active_config_descriptor(dev, &cfg) != LIBUSB_SUCCESS &&
      libusb_get_config_descriptor(dev, 0, &cfg) != LIBUSB_SUCCESS)
    return false;
  for (int i = 0; i < cfg->bNumInterfaces; ++i) {
    const libusb_interface& itf = cfg->interface[i];
    for (int a = 0; a < itf.num_altsetting; ++a) {
      const libusb_interface_descriptor& alt = itf.altsetting[a];
      if (alt.bInterfaceClass != kClassVideo) continue;
      if (alt.bInterfaceSubClass == kSubControl && alt.bAlternateSetting == 0) {
        for (int k = 0; k + 5 <= alt.extra_length;) {
          const uint8_t* p = alt.extra + k;
          if (p[0] < 3) break;
          if (p[1] == kCsInterface && p[2] == VC_HEADER) out.bcdUVC = le16(p + 3);
          k += p[0];
        }
      } else if (alt.bInterfaceSubClass == kSubStreaming) {
        StreamIf* s = nullptr;
        for (auto& x : out.streams)
          if (x.ifnum == alt.bInterfaceNumber) s = &x;
        if (!s) {
          out.streams.push_back({});
          s = &out.streams.back();
          s->ifnum = alt.bInterfaceNumber;
        }
        if (alt.bAlternateSetting == 0) {
          // Class descriptors normally follow the interface; some cards put them after the endpoint.
          std::vector<uint8_t> d(alt.extra, alt.extra + alt.extra_length);
          for (int e = 0; e < alt.bNumEndpoints; ++e)
            d.insert(d.end(), alt.endpoint[e].extra, alt.endpoint[e].extra + alt.endpoint[e].extra_length);
          parseStreamingDescriptors(d, *s);
        }
        for (int e = 0; e < alt.bNumEndpoints; ++e) {
          const libusb_endpoint_descriptor& ep = alt.endpoint[e];
          if (!(ep.bEndpointAddress & 0x80)) continue;
          int type = ep.bmAttributes & 3;
          if (type == LIBUSB_TRANSFER_TYPE_BULK && alt.bAlternateSetting == 0) s->bulkEp = ep.bEndpointAddress;
          if (type == LIBUSB_TRANSFER_TYPE_ISOCHRONOUS)
            s->isoAlts.push_back({alt.bAlternateSetting, ep.bEndpointAddress, endpointBytes(ctx, ep)});
        }
      }
    }
  }
  libusb_free_config_descriptor(cfg);
  out.streams.erase(std::remove_if(out.streams.begin(), out.streams.end(),
                                   [](const StreamIf& s) { return modesOf(s).empty() || (!s.bulkEp && s.isoAlts.empty()); }),
                    out.streams.end());
  return !out.streams.empty();
}

std::string portPath(libusb_device* dev) {
  uint8_t ports[8];
  int n = libusb_get_port_numbers(dev, ports, 8);
  std::string s = std::to_string(libusb_get_bus_number(dev)) + "-";
  for (int i = 0; i < n; ++i) s += (i ? "." : "") + std::to_string(ports[i]);
  return s;
}

std::string sysfsString(const std::string& path, const char* file) {
  std::ifstream f("/sys/bus/usb/devices/" + path + "/" + file);
  std::string s;
  std::getline(f, s);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\n' || s.back() == '\r')) s.pop_back();
  return s;
}

class UsbSource : public Source {
 public:
  ~UsbSource() override { stop(); }

  bool open(const DeviceInfo& d, std::string* err) {
    if (libusb_init(&ctx_) != LIBUSB_SUCCESS) {
      ctx_ = nullptr;
      return fail(err, "libusb wouldn't start");
    }
    libusb_device** list = nullptr;
    ssize_t n = libusb_get_device_list(ctx_, &list);
    libusb_device* found = nullptr;
    for (ssize_t i = 0; i < n; ++i)
      if (portPath(list[i]) == d.id) found = list[i];
    if (found && !readLayout(ctx_, found, layout_)) found = nullptr;
    int e = found ? libusb_open(found, &h_) : LIBUSB_ERROR_NO_DEVICE;
    libusb_free_device_list(list, 1);
    if (e != LIBUSB_SUCCESS) {
      h_ = nullptr;
      return fail(err, e == LIBUSB_ERROR_ACCESS ? "has no permission yet (the one-time USB setup fixes that)"
                                                : std::string("couldn't be opened: ") + libusb_error_name(e));
    }
    libusb_set_auto_detach_kernel_driver(h_, 1);
    return true;
  }

  bool start(const Mode& m, Mailbox* out, std::string* err) override {
    // The format and frame that give this mode, at the nearest frame rate.
    const StreamIf* s = nullptr;
    const FormatDesc* fmt = nullptr;
    const FrameDesc* fr = nullptr;
    uint32_t interval = 0;
    for (auto& si : layout_.streams)
      for (auto& f : si.formats)
        if (f.fmt == m.fmt)
          for (auto& x : f.frames)
            if (x.w == m.w && x.h == m.h)
              for (uint32_t iv : x.intervals)
                if (!fr || std::fabs(1e7 / iv - m.fps) < std::fabs(1e7 / interval - m.fps)) s = &si, fmt = &f, fr = &x, interval = iv;
    if (!fr) return fail(err, "doesn't offer " + m.text());
    ifnum_ = s->ifnum;

    int e = libusb_claim_interface(h_, ifnum_);
    if (e != LIBUSB_SUCCESS) return fail(err, std::string("wouldn't hand over its video: ") + libusb_error_name(e));
    claimed_ = true;

    // Probe, read back what the card agreed to, commit.
    int size = probeLength(layout_.bcdUVC);
    uint8_t probe[48] = {};
    put16(probe + 0, 1);  // bmHint: keep the frame interval
    probe[2] = fmt->index;
    probe[3] = fr->index;
    put32(probe + 4, interval);
    e = control(SET_CUR, VS_PROBE, probe, size);
    if (e < 0 && size > 26) {  // some UVC 1.1 cards only take the 1.0 length
      size = 26;
      e = control(SET_CUR, VS_PROBE, probe, size);
    }
    if (e < 0) return fail(err, std::string("refused the video mode: ") + libusb_error_name(e));
    uint8_t got[48] = {};
    if (control(GET_CUR, VS_PROBE, got, size) >= 26) memcpy(probe, got, size_t(size));
    if (control(SET_CUR, VS_COMMIT, probe, size) < 0) return fail(err, "wouldn't start that mode");

    uint32_t maxFrame = le32(probe + 18), maxPayload = le32(probe + 22);
    size_t raw = rawFrameBytes(m.fmt, m.w, m.h);
    size_t capacity = raw ? raw : std::max<size_t>(maxFrame, size_t(m.w) * m.h * 2);
    capacity = std::min<size_t>(capacity, 64u << 20);
    asm_ = std::make_unique<Assembler>(out, m, capacity, fmt->matrix);
    app::logf("usb: %s, interface %u, UVC %x.%02x, probe %d bytes, max frame %u, max payload %u", m.text().c_str(),
              ifnum_, layout_.bcdUVC >> 8, layout_.bcdUVC & 0xFF, size, maxFrame, maxPayload);

    if (s->bulkEp) {
      // Each bulk transfer holds exactly one payload, so it has to be as big as the biggest payload.
      ep_ = s->bulkEp;
      uint32_t bytes = maxPayload;
      if (bytes == 0 || bytes > (8u << 20)) bytes = 512 * 1024;  // nonsense from the card
      // About 2 MB in flight: an MS2130 on USB 2 asks for 15 KB payloads, and 8 of those left only 3 ms of slack.
      int count = std::max(4, std::min(64, int((2u << 20) / bytes)));
      for (int i = 0; i < count; ++i) addTransfer(false, bytes, 0);
      app::logf("usb: bulk endpoint %02x, %d transfers of %u bytes", ep_, count, bytes);
    } else {
      // The smallest alternate setting that carries one payload per (micro)frame; the biggest if none does.
      const Alt* best = nullptr;
      for (auto& a : s->isoAlts)
        if (maxPayload && a.bytes >= maxPayload && (!best || a.bytes < best->bytes)) best = &a;
      if (!best)
        for (auto& a : s->isoAlts)
          if (!best || a.bytes > best->bytes) best = &a;
      if (!best) return fail(err, "has no video endpoint");
      e = libusb_set_interface_alt_setting(h_, ifnum_, best->alt);
      if (e != LIBUSB_SUCCESS) return fail(err, std::string("wouldn't switch its video on: ") + libusb_error_name(e));
      altSet_ = true;
      ep_ = best->ep;
      // 16 packets is 2 ms at USB 2's 8000 a second, so a frame is handed on soon after its last byte.
      for (int i = 0; i < 10; ++i) addTransfer(true, best->bytes, 16);
      app::logf("usb: isochronous alt %u, endpoint %02x, %u bytes a packet", best->alt, ep_, best->bytes);
    }

    running_ = true;
    alive_ = true;
    for (auto& t : transfers_) {
      e = libusb_submit_transfer(t);
      if (e != LIBUSB_SUCCESS)
        return fail(err, e == LIBUSB_ERROR_NO_MEM ? "ran USB out of memory for video (the one-time setup raises the limit)"
                                                  : std::string("wouldn't start streaming: ") + libusb_error_name(e));
      ++inFlight_;
    }
    events_ = std::thread([this] { eventLoop(); });
    return true;
  }

  void stop() override {
    // Every transfer has to come back before its memory goes: cancel what's out, then let libusb report them all.
    running_ = false;
    if (inFlight_ > 0)
      for (auto& t : transfers_) libusb_cancel_transfer(t);
    if (events_.joinable()) events_.join();
    if (inFlight_ > 0) eventLoop();  // start() failed half way, before the event thread
    for (auto& t : transfers_) {
      delete[] t->buffer;
      libusb_free_transfer(t);
    }
    transfers_.clear();
    if (h_) {
      if (altSet_) libusb_set_interface_alt_setting(h_, ifnum_, 0);
      if (claimed_) libusb_release_interface(h_, ifnum_);
      libusb_close(h_);
      h_ = nullptr;
    }
    altSet_ = claimed_ = false;
    if (ctx_) libusb_exit(ctx_);
    ctx_ = nullptr;
    if (asm_)
      app::logf("usb: stopped after %llu frames, %llu broken, %llu bad headers, %llu transfer errors",
                (unsigned long long)asm_->frames(), (unsigned long long)asm_->broken(),
                (unsigned long long)asm_->badHeaders(), (unsigned long long)errors_);
    asm_.reset();
  }

  bool alive() const override { return alive_; }

 private:
  bool fail(std::string* err, const std::string& e) {
    if (err) *err = e;
    app::logf("usb: %s", e.c_str());
    return false;
  }

  int control(uint8_t req, uint16_t selector, uint8_t* data, int len) {
    uint8_t type = (req & 0x80) ? 0xA1 : 0x21;  // class request to an interface, in or out
    return libusb_control_transfer(h_, type, req, uint16_t(selector << 8), ifnum_, data, uint16_t(len), kTimeoutMs);
  }

  void addTransfer(bool iso, uint32_t bytes, int packets) {
    libusb_transfer* t = libusb_alloc_transfer(iso ? packets : 0);
    uint8_t* buf = new uint8_t[size_t(bytes) * (iso ? packets : 1)];
    if (iso) {
      libusb_fill_iso_transfer(t, h_, ep_, buf, int(bytes * packets), packets, &UsbSource::done, this, 0);
      libusb_set_iso_packet_lengths(t, bytes);
    } else {
      libusb_fill_bulk_transfer(t, h_, ep_, buf, int(bytes), &UsbSource::done, this, 0);
    }
    transfers_.push_back(t);
  }

  void eventLoop() {
    while (inFlight_ > 0) {
      timeval tv{0, 100000};
      libusb_handle_events_timeout_completed(ctx_, &tv, nullptr);
    }
  }

  static void LIBUSB_CALL done(libusb_transfer* t) { static_cast<UsbSource*>(t->user_data)->onDone(t); }

  void onDone(libusb_transfer* t) {
    switch (t->status) {
      case LIBUSB_TRANSFER_COMPLETED:
        if (t->type == LIBUSB_TRANSFER_TYPE_ISOCHRONOUS) {
          for (int i = 0; i < t->num_iso_packets; ++i) {
            const libusb_iso_packet_descriptor& pd = t->iso_packet_desc[i];
            if (pd.status == LIBUSB_TRANSFER_COMPLETED && pd.actual_length)
              asm_->payload(libusb_get_iso_packet_buffer_simple(t, unsigned(i)), pd.actual_length);
          }
        } else if (t->actual_length > 0) {
          asm_->payload(t->buffer, size_t(t->actual_length));
        }
        break;
      case LIBUSB_TRANSFER_NO_DEVICE:
        if (alive_.exchange(false)) app::logf("usb: the card was unplugged");
        running_ = false;
        break;
      case LIBUSB_TRANSFER_CANCELLED: break;
      default:
        // A timeout or a stall now and then is normal on a busy bus; keep going.
        if (++errors_ % 100 == 1)
          app::logf("usb: transfer status %d (%llu so far)", int(t->status), (unsigned long long)errors_);
        break;
    }
    if (running_ && libusb_submit_transfer(t) == LIBUSB_SUCCESS) return;
    --inFlight_;
  }

  Layout layout_;
  libusb_context* ctx_ = nullptr;
  libusb_device_handle* h_ = nullptr;
  uint8_t ifnum_ = 0, ep_ = 0;
  bool claimed_ = false, altSet_ = false;
  std::vector<libusb_transfer*> transfers_;
  std::thread events_;
  std::atomic<bool> running_{false}, alive_{false};
  std::atomic<int> inFlight_{0};
  std::unique_ptr<Assembler> asm_;
  std::atomic<uint64_t> errors_{0};
};

}  // namespace

std::vector<DeviceInfo> listUSB(std::vector<std::string>* problems) {
  std::vector<DeviceInfo> out;
  libusb_context* ctx = nullptr;
  if (libusb_init(&ctx) != LIBUSB_SUCCESS) {
    if (problems) problems->push_back("USB couldn't be read (libusb didn't start)");
    return out;
  }
  libusb_device** list = nullptr;
  ssize_t n = libusb_get_device_list(ctx, &list);
  for (ssize_t i = 0; i < n; ++i) {
    Layout lay;
    if (!readLayout(ctx, list[i], lay)) continue;
    libusb_device_descriptor dd{};
    libusb_get_device_descriptor(list[i], &dd);
    DeviceInfo d;
    d.backend = Backend::USB;
    d.id = portPath(list[i]);
    d.vid = dd.idVendor;
    d.pid = dd.idProduct;
    // Names come from sysfs, which needs no permission, so a card can be named before it can be opened.
    d.name = sysfsString(d.id, "product");
    std::string maker = sysfsString(d.id, "manufacturer");
    if (d.name.empty()) {
      char b[64];
      snprintf(b, sizeof b, "USB video %04x:%04x", d.vid, d.pid);
      d.name = b;
    } else if (!maker.empty() && maker.size() < 24 && d.name.find(maker) == std::string::npos) {
      d.name = maker + " " + d.name;
    }
    d.modes = modesOf(lay.streams[0]);
    d.matrix = lay.streams[0].formats.empty() ? Matrix::BT601 : lay.streams[0].formats[0].matrix;
    libusb_device_handle* h = nullptr;
    int e = libusb_open(list[i], &h);
    if (e == LIBUSB_SUCCESS) libusb_close(h);
    else if (e == LIBUSB_ERROR_ACCESS) d.problem = "has no permission yet (the one-time USB setup fixes that)";
    else d.problem = std::string("can't be opened (") + libusb_error_name(e) + ")";
    if (!d.problem.empty() && problems) problems->push_back(d.name + " " + d.problem);
    out.push_back(d);
  }
  libusb_free_device_list(list, 1);
  libusb_exit(ctx);
  return out;
}

std::unique_ptr<Source> openUSB(const DeviceInfo& d, std::string* err) {
  auto s = std::make_unique<UsbSource>();
  if (!s->open(d, err)) return nullptr;
  return s;
}

}  // namespace cap
