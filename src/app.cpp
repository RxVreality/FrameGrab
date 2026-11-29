#include "app.h"

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>

namespace app {

namespace {
std::mutex g_log;
std::string g_logPath;
}  // namespace

std::string exeDir() {
  char b[4096];
  ssize_t n = readlink("/proc/self/exe", b, sizeof b - 1);
  if (n <= 0) return ".";
  b[n] = 0;
  std::string s(b);
  size_t slash = s.rfind('/');
  return slash == std::string::npos ? "." : s.substr(0, slash);
}

std::string dataDir() {
  const char* home = getenv("HOME");
  std::string d = std::string(home && *home ? home : "/tmp") + "/.local/share";
  mkdir(d.c_str(), 0755);
  d += "/";
  d += kName;
  mkdir(d.c_str(), 0755);
  return d;
}

void setLogFile(const std::string& path) {
  std::lock_guard<std::mutex> l(g_log);
  g_logPath = path;
  // Keep one old log so a crash's lines survive the next start.
  if (!path.empty()) rename(path.c_str(), (path + ".old").c_str());
}

void logf(const char* fmt, ...) {
  char msg[2048];
  va_list a;
  va_start(a, fmt);
  vsnprintf(msg, sizeof msg, fmt, a);
  va_end(a);
  time_t t = time(nullptr);
  struct tm tm;
  localtime_r(&t, &tm);
  char stamp[32];
  strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
  std::lock_guard<std::mutex> l(g_log);
  fprintf(stderr, "%s %s\n", stamp, msg);
  if (!g_logPath.empty())
    if (FILE* f = fopen(g_logPath.c_str(), "a")) {
      fprintf(f, "%s %s\n", stamp, msg);
      fclose(f);
    }
}

double nowSeconds() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace app
