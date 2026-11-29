// Offline checks of everything that doesn't need SteamVR or a capture card: colour conversion (raw and MJPEG), the
// frame handoff, picking a mode, reading UVC descriptors, putting UVC payloads back together, the screen maths and
// the settings file, and the CPU copy of the sharpening. Prints how long conversion takes on this CPU.
#include <turbojpeg.h>

#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unistd.h>
#include <vector>

#include "capture.h"
#include "convert.h"
#include "pacing.h"
#include "screen.h"
#include "sharpen.h"
#include "uvc.h"

using namespace cap;

namespace {

int g_fail = 0, g_pass = 0;

void check(bool ok, const char* fmt, ...) {
  char b[512];
  va_list a;
  va_start(a, fmt);
  vsnprintf(b, sizeof b, fmt, a);
  va_end(a);
  printf("%s %s\n", ok ? "ok  " : "FAIL", b);
  (ok ? g_pass : g_fail)++;
}

bool near(int a, int b, int tol) { return std::abs(a - b) <= tol; }

// ---------------------------------------------------------------- colour

void testRaw() {
  Converter c;
  std::string err;
  uint8_t out[8 * 2 * 4];
  // Limited range: Y 16 is black, 235 is white, whatever the matrix.
  uint8_t yuyv[] = {16, 128, 16, 128, 235, 128, 235, 128};
  check(c.toRGBA(PixelFormat::YUYV, yuyv, sizeof yuyv, 4, 1, out, 16, Matrix::BT709, Range::Limited, &err),
        "YUYV converts");
  check(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 255, "Y16 is black (%d %d %d)", out[0], out[1], out[2]);
  check(out[8] == 255 && out[9] == 255 && out[10] == 255, "Y235 is white (%d %d %d)", out[8], out[9], out[10]);

  // Pure red in BT.709 limited is Y 63, Cb 102, Cr 240; in BT.601 limited it's Y 81, Cb 90, Cr 240.
  uint8_t red709[] = {63, 102, 63, 240};
  c.toRGBA(PixelFormat::YUYV, red709, 4, 2, 1, out, 8, Matrix::BT709, Range::Limited, &err);
  check(near(out[0], 255, 3) && near(out[1], 0, 3) && near(out[2], 0, 3), "BT.709 red is red (%d %d %d)", out[0],
        out[1], out[2]);
  uint8_t red601[] = {81, 90, 81, 240};
  c.toRGBA(PixelFormat::YUYV, red601, 4, 2, 1, out, 8, Matrix::BT601, Range::Limited, &err);
  check(near(out[0], 255, 3) && near(out[1], 0, 3) && near(out[2], 0, 3), "BT.601 red is red (%d %d %d)", out[0],
        out[1], out[2]);
  // Full range: Y 0 black, 255 white.
  uint8_t full[] = {0, 128, 255, 128};
  c.toRGBA(PixelFormat::YUYV, full, 4, 2, 1, out, 8, Matrix::BT709, Range::Full, &err);
  check(out[0] == 0 && out[4] == 255, "full range spans 0..255 (%d, %d)", out[0], out[4]);

  // UYVY is YUYV with the bytes swapped in pairs.
  uint8_t uyvy[] = {102, 63, 240, 63};
  c.toRGBA(PixelFormat::UYVY, uyvy, 4, 2, 1, out, 8, Matrix::BT709, Range::Limited, &err);
  check(near(out[0], 255, 3) && near(out[1], 0, 3), "UYVY red is red (%d %d %d)", out[0], out[1], out[2]);

  // NV12: a 2x2 block of red, chroma in the second plane.
  uint8_t nv12[] = {63, 63, 63, 63, 102, 240};
  c.toRGBA(PixelFormat::NV12, nv12, sizeof nv12, 2, 2, out, 8, Matrix::BT709, Range::Limited, &err);
  check(near(out[0], 255, 3) && near(out[12], 255, 3) && near(out[13], 0, 3), "NV12 red is red in both rows");

  // A short frame is refused and the screen keeps its old picture.
  memset(out, 7, sizeof out);
  check(!c.toRGBA(PixelFormat::YUYV, yuyv, 4, 4, 1, out, 16, Matrix::BT709, Range::Limited, &err) && out[0] == 7,
        "a short frame is refused and nothing is written (%s)", err.c_str());
}

void testThreadsMatch() {
  const uint32_t w = 1920, h = 1080;
  std::vector<uint8_t> yuyv(w * h * 2), nv12(w * h * 3 / 2);
  srand(7);
  for (auto& b : yuyv) b = uint8_t(rand());
  for (auto& b : nv12) b = uint8_t(rand());
  std::vector<uint8_t> a(w * h * 4), b(w * h * 4);
  Converter one, many;
  many.setThreads(4);
  std::string err;
  one.toRGBA(PixelFormat::YUYV, yuyv.data(), yuyv.size(), w, h, a.data(), w * 4, Matrix::BT709, Range::Limited, &err);
  many.toRGBA(PixelFormat::YUYV, yuyv.data(), yuyv.size(), w, h, b.data(), w * 4, Matrix::BT709, Range::Limited, &err);
  check(a == b, "YUYV: four threads give exactly what one does");
  one.toRGBA(PixelFormat::NV12, nv12.data(), nv12.size(), w, h, a.data(), w * 4, Matrix::BT709, Range::Limited, &err);
  many.toRGBA(PixelFormat::NV12, nv12.data(), nv12.size(), w, h, b.data(), w * 4, Matrix::BT709, Range::Limited, &err);
  check(a == b, "NV12: four threads give exactly what one does (bands keep chroma rows whole)");

  // Speed on this CPU, for comparing with the Frame.
  for (int threads : {1, 3}) {
    Converter c;
    c.setThreads(threads);
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 30; ++i)
      c.toRGBA(PixelFormat::YUYV, yuyv.data(), yuyv.size(), w, h, a.data(), w * 4, Matrix::BT709, Range::Limited, &err);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 30;
    printf("time YUYV 1080p, %d thread(s): %.2f ms a frame\n", threads, ms);
  }
}

// A 1080p picture with detail in it, as JPEG, the way an MJPEG card sends it.
std::vector<uint8_t> makeJpeg(uint32_t w, uint32_t h, std::vector<uint8_t>& rgbaOut, bool dropHuffman) {
  rgbaOut.resize(size_t(w) * h * 4);
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; ++x) {
      uint8_t* p = &rgbaOut[(size_t(y) * w + x) * 4];
      p[0] = uint8_t(x * 255 / w);
      p[1] = uint8_t(y * 255 / h);
      p[2] = uint8_t(((x / 64) + (y / 64)) % 2 ? 200 : 40);
      p[3] = 255;
    }
  tjhandle t = tj3Init(TJINIT_COMPRESS);
  tj3Set(t, TJPARAM_QUALITY, 85);
  tj3Set(t, TJPARAM_SUBSAMP, TJSAMP_422);
  unsigned char* jpg = nullptr;
  size_t size = 0;
  tj3Compress8(t, rgbaOut.data(), int(w), 0, int(h), TJPF_RGBA, &jpg, &size);
  std::vector<uint8_t> out(jpg, jpg + size);
  tj3Free(jpg);
  tj3Destroy(t);
  if (dropHuffman) {
    // Many webcams and capture cards leave out the Huffman tables (DHT) and expect the standard ones.
    for (size_t i = 2; i + 4 < out.size();) {
      if (out[i] != 0xFF) break;
      uint8_t marker = out[i + 1];
      size_t len = (size_t(out[i + 2]) << 8) | out[i + 3];
      if (marker == 0xC4) {
        out.erase(out.begin() + long(i), out.begin() + long(i + 2 + len));
        continue;
      }
      if (marker == 0xDA) break;
      i += 2 + len;
    }
  }
  return out;
}

void testJpeg() {
  const uint32_t w = 1920, h = 1080;
  std::vector<uint8_t> want, got(w * h * 4);
  Converter c;
  std::string err;
  for (bool noDht : {false, true}) {
    auto jpg = makeJpeg(w, h, want, noDht);
    bool ok = c.toRGBA(PixelFormat::MJPEG, jpg.data(), jpg.size(), w, h, got.data(), w * 4, Matrix::BT601,
                       Range::Limited, &err);
    double se = 0;
    for (size_t i = 0; i < got.size(); i += 4)
      for (int k = 0; k < 3; ++k) se += double(got[i + k] - want[i + k]) * (got[i + k] - want[i + k]);
    double psnr = 10 * std::log10(255.0 * 255.0 / (se / (w * h * 3.0) + 1e-9));
    check(ok && psnr > 30, "MJPEG 1080p%s decodes to the picture (PSNR %.1f dB) %s", noDht ? " without Huffman tables" : "",
          psnr, err.c_str());
    if (!noDht) {
      auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < 30; ++i)
        c.toRGBA(PixelFormat::MJPEG, jpg.data(), jpg.size(), w, h, got.data(), w * 4, Matrix::BT601, Range::Limited, &err);
      double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 30;
      printf("time MJPEG 1080p decode (%zu KB a frame): %.2f ms a frame\n", jpg.size() / 1024, ms);
    }
  }
  std::vector<uint8_t> junk(5000, 0x55);
  check(!c.toRGBA(PixelFormat::MJPEG, junk.data(), junk.size(), w, h, got.data(), w * 4, Matrix::BT601, Range::Limited,
                  &err),
        "junk isn't taken for a JPEG (%s)", err.c_str());
  auto small = makeJpeg(640, 360, want, false);
  check(!c.toRGBA(PixelFormat::MJPEG, small.data(), small.size(), w, h, got.data(), w * 4, Matrix::BT601,
                  Range::Limited, &err),
        "a JPEG of the wrong size is refused (%s)", err.c_str());
}

// ---------------------------------------------------------------- handoff and modes

void testMailbox() {
  Mailbox m;
  Mailbox::Frame* f = nullptr;
  check(!m.take(f), "nothing to take before anything is published");
  for (int i = 1; i <= 3; ++i) {
    m.writeSlot().len = size_t(i);
    m.publish();
  }
  check(m.take(f) && f->len == 3, "the newest frame is the one taken (len %zu)", f ? f->len : 0);
  check(m.dropped() == 2, "the two older ones count as dropped (%llu)", (unsigned long long)m.dropped());
  // While one is being read, publishing never writes into it.
  Mailbox::Frame* reading = f;
  for (int i = 0; i < 5; ++i) {
    Mailbox::Frame& w = m.writeSlot();
    check(&w != reading, "publish %d doesn't write into the frame being read", i);
    w.len = 100 + size_t(i);
    m.publish();
  }
  m.release();
  check(m.take(f) && f->len == 104, "after release the newest is taken (len %zu)", f ? f->len : 0);
  m.release();

  // Two threads hammering it: the reader only ever sees whole, increasing frames.
  Mailbox box;
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    for (uint64_t n = 1; n <= 200000; ++n) {
      Mailbox::Frame& w = box.writeSlot();
      w.data.assign(16, uint8_t(n));
      w.len = 16;
      w.seq = n;
      box.publish();
    }
    stop = true;
  });
  uint64_t last = 0, seen = 0, torn = 0, backwards = 0;
  while (!stop || box.waitFor(std::chrono::microseconds(1000))) {
    Mailbox::Frame* r = nullptr;
    if (!box.take(r)) continue;
    for (int i = 1; i < 16; ++i)
      if (r->data[i] != r->data[0]) ++torn;
    if (r->seq <= last) ++backwards;
    last = r->seq;
    ++seen;
    box.release();
  }
  writer.join();
  check(torn == 0 && backwards == 0 && seen > 0, "threaded: %llu frames read, none torn or out of order",
        (unsigned long long)seen);
}

void testPickMode() {
  std::vector<Mode> ms2109 = {{PixelFormat::MJPEG, 1920, 1080, 30}, {PixelFormat::MJPEG, 1280, 720, 60},
                              {PixelFormat::YUYV, 1920, 1080, 5},   {PixelFormat::YUYV, 640, 480, 30},
                              {PixelFormat::MJPEG, 3840, 2160, 30}};
  Mode m = pickMode(ms2109);
  check(m.w == 1280 && m.fps == 60, "a USB 2 card: 720p at 60 beats 1080p at 30 (%s)", m.text().c_str());
  std::vector<Mode> good = {{PixelFormat::MJPEG, 1920, 1080, 60}, {PixelFormat::YUYV, 1920, 1080, 60},
                            {PixelFormat::MJPEG, 1280, 720, 60}, {PixelFormat::MJPEG, 2560, 1440, 60}};
  m = pickMode(good);
  check(m.w == 1920 && m.fmt == PixelFormat::YUYV, "same size and rate: raw beats MJPEG, 1440p is over the cap (%s)",
        m.text().c_str());
  m = pickMode(good, 1440);
  check(m.h == 1440, "with a 1440 cap, 1440p is picked (%s)", m.text().c_str());
  std::vector<Mode> ntsc = {{PixelFormat::MJPEG, 1920, 1080, 59.94}, {PixelFormat::MJPEG, 1920, 1080, 30}};
  check(pickMode(ntsc).fps > 59, "59.94 counts as 60");

  // My Warrky (MS2130, 345f:2130) on the Frame's USB 2 port, as it listed itself on 2026-11-29. FrameGrab first
  // picked 1280x1024 (most pixels at 60) and the screen came out squashed.
  std::vector<Mode> warrky;
  auto mj = [&](uint32_t w, uint32_t h, std::initializer_list<double> rates) {
    for (double r : rates) warrky.push_back({PixelFormat::MJPEG, w, h, r});
  };
  mj(1920, 1080, {50, 30, 25, 20, 10});
  mj(1600, 1200, {50, 30, 25, 20, 10});
  mj(1360, 768, {60, 50, 30, 20, 10});
  mj(1280, 1024, {60, 50, 30, 20, 10});
  mj(1280, 960, {60, 50, 30, 20, 10});
  mj(1280, 720, {60, 50, 30, 20, 10});
  mj(1024, 768, {60, 50, 30, 20, 10});
  mj(720, 480, {60, 50, 30, 20, 10});
  warrky.push_back({PixelFormat::YUYV, 1920, 1080, 10});
  warrky.push_back({PixelFormat::YUYV, 1920, 1080, 5});
  m = pickMode(warrky);
  check(m.w == 1360 && m.h == 768 && m.fps == 60, "the Warrky's smooth 16:9 mode is picked, not 1280x1024 (%s)",
        m.text().c_str());
  auto ch = pictureChoices(warrky);
  check(ch.size() == 3, "the Warrky gets three Picture choices (%zu)", ch.size());
  if (ch.size() == 3) {
    check(ch[1].w == 1920 && ch[1].fps == 50 && ch[1].fmt == PixelFormat::MJPEG, "second: sharpest at its best rate (%s)",
          ch[1].text().c_str());
    check(ch[2].w == 1920 && ch[2].fps == 30, "third: sharpest at 30 (%s)", ch[2].text().c_str());
  }
  check(Mode{PixelFormat::MJPEG, 1360, 768, 60}.wide() && !Mode{PixelFormat::MJPEG, 1280, 1024, 60}.wide(),
        "1360x768 counts as 16:9, 1280x1024 doesn't");
  check(Mode{PixelFormat::MJPEG, 1360, 768, 60}.key() == "1360x768 60 MJPEG", "a mode is saved as \"%s\"",
        Mode{PixelFormat::MJPEG, 1360, 768, 60}.key().c_str());
  auto two = pictureChoices({{PixelFormat::YUYV, 1920, 1080, 60}, {PixelFormat::YUYV, 1920, 1080, 30}});
  check(two.size() == 2 && two[0].fps == 60 && two[1].fps == 30, "the test picture's choices are 60 then 30 (%zu)",
        two.size());
}

// ---------------------------------------------------------------- UVC descriptors and payloads

void add(std::vector<uint8_t>& d, std::initializer_list<int> bytes) {
  for (int b : bytes) d.push_back(uint8_t(b));
}
void add32(std::vector<uint8_t>& d, uint32_t v) {
  for (int i = 0; i < 4; ++i) d.push_back(uint8_t(v >> (8 * i)));
}

// The streaming descriptors of a typical USB 2 HDMI card: MJPEG 1080p30/720p60, YUY2 at small sizes, BT.709.
std::vector<uint8_t> cardDescriptors(bool frameBasedMjpeg) {
  std::vector<uint8_t> d;
  add(d, {14, 0x24, 0x01, 2, 0, 0, 0x81, 0, 2, 0, 0, 0, 1, 0});  // input header (contents unused here)
  if (frameBasedMjpeg) {
    // VS_FORMAT_FRAME_BASED with the MJPG GUID
    add(d, {28, 0x24, 0x10, 1, 2, 'M', 'J', 'P', 'G', 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71, 16, 1, 0, 0, 0, 0, 1});
  } else {
    add(d, {11, 0x24, 0x06, 1, 2, 1, 1, 0, 0, 0, 0});  // VS_FORMAT_MJPEG, index 1, 2 frames
  }
  auto frame = [&](uint8_t sub, uint8_t idx, uint16_t w, uint16_t h, std::initializer_list<uint32_t> ivs) {
    bool fb = sub == 0x11;
    std::vector<uint8_t> f;
    add(f, {0, 0x24, sub, idx, 0, w & 0xFF, w >> 8, h & 0xFF, h >> 8});
    add32(f, 1000000);
    add32(f, 100000000);
    if (!fb) add32(f, uint32_t(w) * h * 2);
    add32(f, *ivs.begin());
    f.push_back(uint8_t(ivs.size()));
    if (fb) add32(f, 0);  // dwBytesPerLine
    for (uint32_t iv : ivs) add32(f, iv);
    f[0] = uint8_t(f.size());
    d.insert(d.end(), f.begin(), f.end());
  };
  uint8_t mjFrame = frameBasedMjpeg ? 0x11 : 0x07;
  frame(mjFrame, 1, 1920, 1080, {333333, 666666});
  frame(mjFrame, 2, 1280, 720, {166666, 333333});
  add(d, {6, 0x24, 0x0D, 1, 1, 1});  // colour: BT.709 primaries, transfer, matrix
  // VS_FORMAT_UNCOMPRESSED YUY2, index 2, 1 frame
  add(d, {27, 0x24, 0x04, 2, 1, 'Y', 'U', 'Y', '2', 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71, 16, 1, 0, 0, 0, 0});
  frame(0x05, 1, 640, 480, {333333});
  // Something the parser doesn't know, to be skipped.
  add(d, {5, 0x24, 0x0F, 0, 0});
  return d;
}

void testDescriptors() {
  for (bool fb : {false, true}) {
    uvc::StreamIf s;
    uvc::parseStreamingDescriptors(cardDescriptors(fb), s);
    auto modes = uvc::modesOf(s);
    check(s.formats.size() == 2, "%s: two formats found (%zu)", fb ? "frame-based" : "MJPEG", s.formats.size());
    check(modes.size() == 5, "%s: five modes (%zu)", fb ? "frame-based" : "MJPEG", modes.size());
    bool has720p60 = false;
    for (auto& m : modes) has720p60 |= m.fmt == PixelFormat::MJPEG && m.w == 1280 && m.fps == 60;
    check(has720p60, "%s: MJPEG 720p60 is there", fb ? "frame-based" : "MJPEG");
    check(!s.formats.empty() && s.formats[0].matrix == Matrix::BT709, "the colour descriptor sets BT.709");
    check(s.formats.size() == 2 && s.formats[1].matrix == Matrix::BT601, "a format without one stays BT.601");
    check(s.formats.size() == 2 && s.formats[1].fmt == PixelFormat::YUYV, "the YUY2 GUID is read as YUYV");
  }
  // Cut short anywhere: never crashes, never invents a frame.
  auto d = cardDescriptors(false);
  for (size_t cut = 0; cut < d.size(); ++cut) {
    uvc::StreamIf s;
    uvc::parseStreamingDescriptors(std::vector<uint8_t>(d.begin(), d.begin() + long(cut)), s);
    for (auto& m : uvc::modesOf(s))
      if (m.w == 0 || m.fps <= 0) check(false, "a cut descriptor gave a mode with no size or rate");
  }
  check(true, "descriptors cut short at every length don't crash");
  check(uvc::probeLength(0x0100) == 26 && uvc::probeLength(0x0110) == 34 && uvc::probeLength(0x0150) == 48,
        "probe length follows the UVC version");
}

std::vector<uint8_t> pay(bool fid, bool eof, std::initializer_list<int> body, bool err = false, uint8_t hl = 2) {
  std::vector<uint8_t> p(hl, 0);
  p[0] = hl;
  p[1] = uint8_t(0x80 | (fid ? 1 : 0) | (eof ? 2 : 0) | (err ? 0x40 : 0));
  for (int b : body) p.push_back(uint8_t(b));
  return p;
}

void testAssembler() {
  // Raw 2x2 YUYV: 8 bytes a frame.
  Mode m{PixelFormat::YUYV, 2, 2, 60};
  Mailbox box;
  uvc::Assembler a(&box, m, 8, Matrix::BT709);
  Mailbox::Frame* f = nullptr;
  auto feed = [&](const std::vector<uint8_t>& p) { a.payload(p.data(), p.size()); };
  feed(pay(0, 0, {1, 2, 3, 4}));
  feed(pay(0, 1, {5, 6, 7, 8}, false, 12));  // 12-byte header with PTS/SCR
  check(box.take(f) && f->len == 8 && f->data[0] == 1 && f->data[7] == 8, "two payloads and EOF make one frame");
  box.release();
  feed(pay(1, 0, {9, 9, 9, 9}));
  feed(pay(1, 0, {9, 9, 9, 9}));
  feed(pay(0, 0, {1, 1, 1, 1}));  // FID flipped without EOF: the previous frame is done
  check(box.take(f) && f->data[0] == 9, "a flipped FID ends a frame that had no EOF");
  box.release();
  feed(pay(0, 1, {1, 1, 1, 1}));
  check(box.take(f) && f->data[0] == 1, "and the next frame starts with the payload that flipped it");
  box.release();
  feed(pay(1, 0, {2, 2, 2, 2}, true));
  feed(pay(1, 1, {2, 2, 2, 2}));
  check(!box.take(f), "a frame with ERR set is dropped");
  feed(pay(0, 1, {3, 3}));
  check(!box.take(f), "a raw frame that's too short is dropped");
  uint8_t junk[] = {40, 0x80, 1, 2};
  a.payload(junk, sizeof junk);
  check(a.badHeaders() == 1, "a header longer than its payload is ignored");
  feed(pay(1, 0, {4, 4, 4, 4}));
  feed(pay(1, 0, {4, 4, 4, 4}));
  feed(pay(1, 1, {4, 4, 4, 4}));  // 12 bytes for an 8-byte frame
  check(!box.take(f), "more bytes than a frame holds means a lost end: dropped");

  Mode mj{PixelFormat::MJPEG, 2, 2, 60};
  Mailbox box2;
  uvc::Assembler j(&box2, mj, 64, Matrix::BT601);
  auto feedj = [&](const std::vector<uint8_t>& p) { j.payload(p.data(), p.size()); };
  feedj(pay(0, 1, {0x12, 0x34, 0x56, 0x78, 0x9A}));
  check(!box2.take(f), "an MJPEG frame that doesn't start FF D8 is dropped");
  feedj(pay(1, 0, {0xFF, 0xD8, 0, 0}));
  feedj(pay(1, 1, {0, 0, 0xFF, 0xD9}));
  check(box2.take(f) && f->len == 8, "an MJPEG frame of any length is passed on (len %zu)", f ? f->len : 0);
  box2.release();
}

// ---------------------------------------------------------------- screen maths and settings

void testSettings() {
  std::string path = "/tmp/framegrab-test-settings.txt";
  screen::Settings a;
  a.device = "MACROSILICON WARRKY USB 3.0";
  a.mode = "1920x1080 50 MJPEG";
  a.sound = false;
  a.sharpen = 3;
  check(a.save(path), "settings save");
  screen::Settings b;
  check(b.load(path) && b.device == a.device && b.mode == a.mode && !b.sound && b.sharpen == 3,
        "and load back the same");
  // A settings file from the overlay version: its screen keys are ignored, the rest is kept.
  FILE* f = fopen(path.c_str(), "w");
  fputs("distance = 2.45\nwidth = 3.32\ncurved = yes\nlights = 2\ndevice = ShadowCast 3\nnonsense\n", f);
  fclose(f);
  screen::Settings z;
  check(z.load(path) && z.device == "ShadowCast 3" && z.sound,
        "an old settings file still loads, and sound defaults to on");
  f = fopen(path.c_str(), "w");
  fputs("sharpen = banana\n", f);
  fclose(f);
  screen::Settings y;
  check(y.load(path) && y.sharpen == fx::kSharpenDefault, "a sharpen level it doesn't know is Medium");
  // Keys from another build or a newer version are written back as they were; the overlay version's screen keys go,
  // and so does test_picture (it once kept FrameGrab on the test picture with a card plugged in).
  f = fopen(path.c_str(), "w");
  fputs("stereo = side by side\nlights = 2\ntest_picture = yes\nsharpen = strong\n", f);
  fclose(f);
  screen::Settings x;
  x.load(path);
  x.sound = false;
  check(x.save(path), "settings with a key from another build save");
  std::string kept;
  if (FILE* r = fopen(path.c_str(), "r")) {
    char buf[1024];
    size_t n = fread(buf, 1, sizeof buf - 1, r);
    buf[n] = 0;
    kept = buf;
    fclose(r);
  }
  check(kept.find("stereo = side by side") != std::string::npos && kept.find("lights") == std::string::npos &&
            kept.find("test_picture") == std::string::npos && kept.find("sharpen = strong") != std::string::npos &&
            kept.find("sound = off") != std::string::npos,
        "and keep it, drop the old screen keys and test_picture, and still save their own");
  unlink(path.c_str());
}

// ---------------------------------------------------------------- sharpening (the CPU copy of the GPU's maths)

// A w x h grey picture from a function of x and y (0..255).
template <class F>
std::vector<uint8_t> greyPicture(uint32_t w, uint32_t h, F f) {
  std::vector<uint8_t> p(size_t(w) * h * 4);
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; ++x) {
      uint8_t* q = &p[(size_t(y) * w + x) * 4];
      q[0] = q[1] = q[2] = uint8_t(f(x, y));
      q[3] = 255;
    }
  return p;
}

void testSharpen() {
  const uint32_t w = 32, h = 8;
  std::vector<uint8_t> out(size_t(w) * h * 4);

  auto flat = greyPicture(w, h, [](uint32_t, uint32_t) { return 140; });
  bool same = true;
  for (int lv = 0; lv < fx::kSharpenLevels; ++lv) {
    fx::sharpenCpu(flat.data(), out.data(), w, h, fx::sharpenFor(lv));
    same &= out == flat;
  }
  check(same, "sharpening leaves a flat grey picture exactly as it was, at every level");

  // A soft step from 60 to 190 over four pixels: its shoulders are pushed apart (darker below, lighter above), which
  // is what makes it look crisper. Far from it nothing changes.
  auto soft = greyPicture(w, h, [](uint32_t x, uint32_t) { return x < 14 ? 60 : x > 17 ? 190 : 60 + int(x - 13) * 26; });
  fx::sharpenCpu(soft.data(), out.data(), w, h, fx::sharpenFor(0));
  check(out == soft, "Off changes nothing");
  auto span = [&](const std::vector<uint8_t>& p) { return p[(4 * w + 18) * 4] - p[(4 * w + 13) * 4]; };
  int across[fx::kSharpenLevels] = {span(soft), 0, 0, 0};
  bool farSame = true;
  for (int lv = 1; lv < fx::kSharpenLevels; ++lv) {
    fx::sharpenCpu(soft.data(), out.data(), w, h, fx::sharpenFor(lv));
    across[lv] = span(out);
    farSame &= out[(4 * w + 3) * 4] == 60 && out[(4 * w + 28) * 4] == 190;
  }
  check(across[0] < across[1] && across[1] < across[2] && across[2] < across[3],
        "a soft edge gets more contrast at each level (%d, %d, %d, %d)", across[0], across[1], across[2], across[3]);
  check(farSame, "flat parts away from the edge don't change");

  // Black right next to white has no room to go further: no halo, nothing changes.
  auto hard = greyPicture(w, h, [](uint32_t x, uint32_t) { return x < 16 ? 0 : 255; });
  fx::sharpenCpu(hard.data(), out.data(), w, h, fx::sharpenFor(3));
  check(out == hard, "a hard black/white edge is left alone (no halos)");

  // A dark grey line on mid grey: sharpened, but the result stays inside black..white and the line keeps its place.
  auto line = greyPicture(w, h, [](uint32_t x, uint32_t) { return x == 10 ? 90 : 128; });
  fx::sharpenCpu(line.data(), out.data(), w, h, fx::sharpenFor(2));
  int mid = out[(4 * w + 10) * 4], side = out[(4 * w + 9) * 4];
  check(mid < 90 && side > 128 && side < 160, "a thin line gets darker in the middle with a light edge (%d, %d)", mid,
        side);

  // One bright speck: the noise guard sharpens it less than Strong, which has no guard.
  auto speck = greyPicture(w, h, [](uint32_t x, uint32_t y) { return x == 8 && y == 4 ? 150 : 120; });
  fx::sharpenCpu(speck.data(), out.data(), w, h, fx::sharpenFor(2));
  int guarded = out[(4 * w + 8) * 4];
  fx::sharpenCpu(speck.data(), out.data(), w, h, fx::Sharpen{1.0f, false});
  int unguarded = out[(4 * w + 8) * 4];
  check(guarded > 150 && guarded < unguarded, "a lone speck is boosted less with the noise guard (%d vs %d)", guarded,
        unguarded);

  // Colour: a red/blue edge mustn't change hue in the flat parts, and alpha always comes out 255.
  std::vector<uint8_t> col(size_t(w) * h * 4);
  for (uint32_t i = 0; i < w * h; ++i) {
    bool left = (i % w) < 16;
    col[i * 4 + 0] = left ? 200 : 30;
    col[i * 4 + 1] = 40;
    col[i * 4 + 2] = left ? 30 : 200;
    col[i * 4 + 3] = 7;
  }
  fx::sharpenCpu(col.data(), out.data(), w, h, fx::sharpenFor(3));
  const uint8_t* a = &out[(4 * w + 4) * 4];
  check(a[0] == 200 && a[1] == 40 && a[2] == 30 && a[3] == 255, "colour stays put away from edges, alpha is 255");

  check(fx::sharpenFromKey("medium") == 2 && fx::sharpenFromKey("3") == 3 && fx::sharpenFromKey("off") == 0 &&
            fx::sharpenFromKey("banana") == -1 && fx::sharpenFromKey("9") == -1,
        "sharpen levels read from words and digits");
}

}  // namespace

// ---------------------------------------------------------------- smooth motion's timing

void testPacing() {
  using namespace pacing;
  const double P = 1 / 60.0, T = 1 / 90.0;
  uint32_t seed = 7;
  auto jitter = [&] {  // -2..+2 ms, like frames coming off USB
    seed = seed * 1103515245u + 12345u;
    return ((seed >> 16) & 1023) / 1023.0 * 0.004 - 0.002;
  };

  SourceClock c;
  c.reset(P);
  double prev = 0, worst = 0;
  for (int i = 0; i < 600; ++i) {
    double t = c.add(10 + i * P + jitter());
    if (i > 60) worst = std::max(worst, std::fabs((t - prev) - P));
    prev = t;
  }
  check(worst < 0.0008, "frames arriving +-2 ms off the beat are put back within %.2f ms of it", worst * 1000);

  c.reset(P);
  double t9 = 0, t11 = 0;
  for (int i = 0; i < 12; ++i) {
    if (i == 10) continue;  // lost over USB
    double t = c.add(20 + i * P);
    if (i == 9) t9 = t;
    if (i == 11) t11 = t;
  }
  check(std::fabs((t11 - t9) - 2 * P) < 1e-4, "a lost frame leaves a gap of two beats (%.2f ms)", (t11 - t9) * 1000);

  c.reset(P);
  for (int i = 0; i < 1800; ++i) c.add(30 + i / 59.94);
  check(std::fabs(c.period() - 1 / 59.94) < 2e-5, "a card that really runs at 59.94 is followed (%.4f fps)",
        1 / c.period());

  // 60 fps into a 90 Hz headset: each picture is two thirds of a frame further on.
  Timeline tl(P);
  for (int k = 0; k < 6; ++k) tl.add(k % 4, k * P, false);
  bool allBetween = true, even = true;
  double lastT = -1;
  for (double at = 3.05 * P; at < 5 * P; at += T) {
    Shot s = tl.at(at, false);
    double want = at / P - std::floor(at / P);
    if (s.kind != Shot::Between) allBetween = false;
    else if (std::fabs(s.t - want) > 1e-4 || s.b != int(std::floor(at / P) + 1) % 4) even = false;
    lastT = s.t;
  }
  check(allBetween, "between frames, every picture is drawn between two of them");
  check(even, "each at the right point between them (last %.3f)", lastT);
  Shot past = tl.at(5 * P + 0.001, false);
  check(past.kind == Shot::Hold && past.a == 5 % 4, "past the newest frame, smooth holds it until the next comes");
  Shot ahead = tl.at(5 * P + P / 2, true);
  check(ahead.kind == Shot::Ahead && std::fabs(ahead.t - 0.5f) < 1e-3 && ahead.b == 5 % 4,
        "and low delay guesses ahead from it instead (%.3f of a frame)", ahead.t);
  check(tl.at(5 * P + 2 * P, true).kind == Shot::Hold, "but not more than a frame and a half ahead");

  // A 30 fps game: each picture comes twice, the repeats never reach the timeline.
  Timeline half(P);
  for (int k = 0; k < 15; ++k) half.add(k % 4, k * 2 * P, false);
  check(std::fabs(half.gap() - 2 * P) < 0.001, "a 30 fps game's gap is learnt as two frames within half a second (%.1f ms)",
        half.gap() * 1000);
  Shot mid = half.at(27 * P, false);
  check(mid.kind == Shot::Between && std::fabs(mid.t - 0.5f) < 1e-3, "and drawn across: halfway is %.3f", mid.t);

  // A still menu, then motion: the first moment of motion isn't played slowly over the whole still spell.
  Timeline still(P);
  still.add(0, 0, false);
  still.add(1, P, false);
  still.add(2, 1.0, false);
  check(still.at(0.5, false).kind == Shot::Hold && still.at(0.5, false).a == 1, "during a still spell the picture holds");
  Shot wake = still.at(1.0 - P / 2, false);
  check(wake.kind == Shot::Between && wake.t > 0.2f, "and moves over about one frame when motion starts (%.2f)", wake.t);

  // A scene change: whole pictures, switching halfway.
  Timeline cut(P);
  cut.add(0, 0, false);
  cut.add(1, P, true);
  check(cut.at(P * 0.25, false).kind == Shot::Hold && cut.at(P * 0.25, false).a == 0 &&
            cut.at(P * 0.75, false).kind == Shot::Hold && cut.at(P * 0.75, false).a == 1,
        "across a scene change, whole pictures only");
  check(cut.at(P * 1.5, true).kind == Shot::Hold, "and no guessing ahead from one");

  Delay d;
  d.reset(0.030);
  d.step(0.040);
  check(std::fabs(d.value() - 0.031) < 1e-9, "the delay goes up at most 1 ms a picture");
  d.reset(0.030);
  d.step(0.020);
  check(std::fabs(d.value() - 0.0299) < 1e-9, "and down 0.1 ms a picture, so motion never visibly speeds up");
  d.reset(0.200);
  d.step(0.030);
  check(std::fabs(d.value() - 0.198) < 1e-9, "but far too much delay (after a hitch) comes off 2 ms a picture");
  PeakHold ph;
  ph.reset(0);
  ph.add(0.008);
  ph.add(0.004);
  check(std::fabs(ph.value() - 0.0075) < 1e-9, "the slowest recent frame is remembered and forgotten slowly");
  ph.add(0.4);
  check(std::fabs(ph.value() - 0.05) < 1e-9, "and a 400 ms hitch counts as 50 ms");
}

int main() {
  testPacing();
  testRaw();
  testThreadsMatch();
  testJpeg();
  testMailbox();
  testPickMode();
  testDescriptors();
  testAssembler();
  testSettings();
  testSharpen();
  printf("%d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
