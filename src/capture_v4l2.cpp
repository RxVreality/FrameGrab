// The capture card through the kernel's UVC driver (/dev/videoN). SteamOS on the Frame doesn't ship that driver yet,
// but people who build it themselves have it, and if Valve turns it on this is the better route: the kernel owns the
// USB side and the card shows up for other programs too.
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <thread>

#include "app.h"
#include "capture.h"

namespace cap {

namespace {

int xioctl(int fd, unsigned long req, void* arg) {
  int r;
  do r = ioctl(fd, req, arg);
  while (r < 0 && errno == EINTR);
  return r;
}

PixelFormat fromFourcc(uint32_t f) {
  switch (f) {
    case V4L2_PIX_FMT_YUYV: return PixelFormat::YUYV;
    case V4L2_PIX_FMT_UYVY: return PixelFormat::UYVY;
    case V4L2_PIX_FMT_NV12: return PixelFormat::NV12;
    case V4L2_PIX_FMT_MJPEG: return PixelFormat::MJPEG;
    case V4L2_PIX_FMT_RGB24: return PixelFormat::RGB24;
    case V4L2_PIX_FMT_BGR24: return PixelFormat::BGR24;
    default: return PixelFormat::Unknown;
  }
}

uint32_t toFourcc(PixelFormat f) {
  switch (f) {
    case PixelFormat::YUYV: return V4L2_PIX_FMT_YUYV;
    case PixelFormat::UYVY: return V4L2_PIX_FMT_UYVY;
    case PixelFormat::NV12: return V4L2_PIX_FMT_NV12;
    case PixelFormat::MJPEG: return V4L2_PIX_FMT_MJPEG;
    case PixelFormat::RGB24: return V4L2_PIX_FMT_RGB24;
    case PixelFormat::BGR24: return V4L2_PIX_FMT_BGR24;
    default: return 0;
  }
}

uint16_t hexFile(const std::string& path) {
  std::ifstream f(path);
  std::string s;
  f >> s;
  return s.empty() ? 0 : uint16_t(strtoul(s.c_str(), nullptr, 16));
}

std::vector<Mode> enumerate(int fd) {
  std::vector<Mode> out;
  for (uint32_t i = 0;; ++i) {
    v4l2_fmtdesc fd_{};
    fd_.index = i;
    fd_.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_ENUM_FMT, &fd_) < 0) break;
    PixelFormat pf = fromFourcc(fd_.pixelformat);
    if (pf == PixelFormat::Unknown) continue;
    for (uint32_t j = 0;; ++j) {
      v4l2_frmsizeenum fs{};
      fs.index = j;
      fs.pixel_format = fd_.pixelformat;
      if (xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) < 0 || fs.type != V4L2_FRMSIZE_TYPE_DISCRETE) break;
      for (uint32_t k = 0;; ++k) {
        v4l2_frmivalenum fi{};
        fi.index = k;
        fi.pixel_format = fd_.pixelformat;
        fi.width = fs.discrete.width;
        fi.height = fs.discrete.height;
        if (xioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &fi) < 0) break;
        if (fi.type != V4L2_FRMIVAL_TYPE_DISCRETE) {
          if (fi.stepwise.min.numerator)
            out.push_back({pf, fs.discrete.width, fs.discrete.height,
                           std::round(100.0 * fi.stepwise.min.denominator / fi.stepwise.min.numerator) / 100.0});
          break;
        }
        if (fi.discrete.numerator)
          out.push_back({pf, fs.discrete.width, fs.discrete.height,
                         std::round(100.0 * fi.discrete.denominator / fi.discrete.numerator) / 100.0});
      }
    }
  }
  return out;
}

class V4L2Source : public Source {
 public:
  explicit V4L2Source(const DeviceInfo& d) : info_(d) {}
  ~V4L2Source() override { stop(); }

  bool start(const Mode& m, Mailbox* out, std::string* err) override {
    auto fail = [&](const std::string& e) {
      if (err) *err = e;
      app::logf("v4l2: %s", e.c_str());
      stop();
      return false;
    };
    out_ = out;
    mode_ = m;
    fd_ = ::open(info_.id.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) return fail(std::string("couldn't open ") + info_.id + ": " + strerror(errno));
    v4l2_format f{};
    f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    f.fmt.pix.width = m.w;
    f.fmt.pix.height = m.h;
    f.fmt.pix.pixelformat = toFourcc(m.fmt);
    f.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(fd_, VIDIOC_S_FMT, &f) < 0) return fail(std::string("the card refused ") + m.text());
    if (f.fmt.pix.width != m.w || f.fmt.pix.height != m.h || f.fmt.pix.pixelformat != toFourcc(m.fmt))
      return fail("the card changed the mode to something else");
    matrix_ = f.fmt.pix.colorspace == V4L2_COLORSPACE_REC709 ? Matrix::BT709 : Matrix::BT601;
    range_ = f.fmt.pix.quantization == V4L2_QUANTIZATION_FULL_RANGE ? Range::Full : Range::Limited;
    v4l2_streamparm sp{};
    sp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    sp.parm.capture.timeperframe.numerator = 100;
    sp.parm.capture.timeperframe.denominator = uint32_t(std::lround(m.fps * 100));
    xioctl(fd_, VIDIOC_S_PARM, &sp);

    v4l2_requestbuffers rb{};
    rb.count = 4;
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    rb.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd_, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 2) return fail("the card gave no video buffers");
    for (uint32_t i = 0; i < rb.count; ++i) {
      v4l2_buffer b{};
      b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      b.memory = V4L2_MEMORY_MMAP;
      b.index = i;
      if (xioctl(fd_, VIDIOC_QUERYBUF, &b) < 0) return fail("couldn't read a video buffer");
      void* p = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, b.m.offset);
      if (p == MAP_FAILED) return fail("couldn't map a video buffer");
      bufs_.push_back({p, b.length});
      if (xioctl(fd_, VIDIOC_QBUF, &b) < 0) return fail("couldn't queue a video buffer");
    }
    v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd_, VIDIOC_STREAMON, &t) < 0) return fail(std::string("the video wouldn't start: ") + strerror(errno));
    streaming_ = true;
    running_ = alive_ = true;
    thread_ = std::thread([this] { loop(); });
    app::logf("v4l2: %s on %s", m.text().c_str(), info_.id.c_str());
    return true;
  }

  void stop() override {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    if (streaming_) {
      v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      xioctl(fd_, VIDIOC_STREAMOFF, &t);
      streaming_ = false;
    }
    for (auto& b : bufs_) munmap(b.first, b.second);
    bufs_.clear();
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

  bool alive() const override { return alive_; }

 private:
  void loop() {
    size_t expected = rawFrameBytes(mode_.fmt, mode_.w, mode_.h);
    while (running_) {
      pollfd p{fd_, POLLIN, 0};
      int r = poll(&p, 1, 200);
      if (r <= 0) continue;
      if (p.revents & (POLLERR | POLLHUP)) {
        app::logf("v4l2: the card went away");
        alive_ = false;
        return;
      }
      v4l2_buffer b{};
      b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      b.memory = V4L2_MEMORY_MMAP;
      if (xioctl(fd_, VIDIOC_DQBUF, &b) < 0) {
        if (errno == ENODEV) {
          alive_ = false;
          return;
        }
        continue;
      }
      bool ok = !(b.flags & V4L2_BUF_FLAG_ERROR) && b.bytesused > 0 && (!expected || b.bytesused >= expected);
      if (ok) {
        Mailbox::Frame& f = out_->writeSlot();
        if (f.data.size() < b.bytesused) f.data.resize(b.bytesused);
        memcpy(f.data.data(), bufs_[b.index].first, b.bytesused);
        f.len = b.bytesused;
        f.mode = mode_;
        f.matrix = matrix_;
        f.range = range_;
        f.arrived = Clock::now();
        out_->publish();
      }
      xioctl(fd_, VIDIOC_QBUF, &b);
    }
  }

  DeviceInfo info_;
  int fd_ = -1;
  bool streaming_ = false;
  std::vector<std::pair<void*, size_t>> bufs_;
  std::thread thread_;
  std::atomic<bool> running_{false}, alive_{false};
  Mailbox* out_ = nullptr;
  Mode mode_;
  Matrix matrix_ = Matrix::BT601;
  Range range_ = Range::Limited;
};

}  // namespace

std::vector<DeviceInfo> listV4L2(std::vector<std::string>* problems) {
  std::vector<DeviceInfo> out;
  DIR* d = opendir("/sys/class/video4linux");
  if (!d) return out;
  while (dirent* e = readdir(d)) {
    std::string n = e->d_name;
    if (n.rfind("video", 0) != 0) continue;
    // Only devices the USB video driver owns. The Frame has two dozen video nodes of its own (qcom-camss, the cameras
    // tracking depends on, and the video decoder), and they must never be opened: decided from sysfs alone.
    char link[512];
    ssize_t ln = readlink(("/sys/class/video4linux/" + n + "/device/driver").c_str(), link, sizeof link - 1);
    if (ln <= 0) continue;
    link[ln] = 0;
    const char* drv = strrchr(link, '/');
    if (strcmp(drv ? drv + 1 : link, "uvcvideo") != 0) continue;
    std::string dev = "/dev/" + n;
    int fd = ::open(dev.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
      if (problems && errno == EACCES) problems->push_back(dev + " can't be opened (permission)");
      continue;
    }
    v4l2_capability cap{};
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
      uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
      if ((caps & V4L2_CAP_VIDEO_CAPTURE) && (caps & V4L2_CAP_STREAMING)) {
        DeviceInfo di;
        di.backend = Backend::V4L2;
        di.id = dev;
        di.name = reinterpret_cast<const char*>(cap.card);
        std::string sys = "/sys/class/video4linux/" + n + "/device/../";
        di.vid = hexFile(sys + "idVendor");
        di.pid = hexFile(sys + "idProduct");
        di.modes = enumerate(fd);
        if (!di.modes.empty()) out.push_back(di);
      }
    }
    ::close(fd);
  }
  closedir(d);
  return out;
}

std::unique_ptr<Source> openV4L2(const DeviceInfo& d, std::string* err) {
  (void)err;
  return std::make_unique<V4L2Source>(d);
}

}  // namespace cap
