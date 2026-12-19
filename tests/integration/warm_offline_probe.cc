// A cold run is enough: what a job read once through the cache, a later job reads with the origin
// gone. Here for a file that has a replica (recompress = on), whose reads come in two kinds: the
// replica's records, past the file's original end, and the file's original bytes at their original
// offsets, among them the original bytes of baskets the replica relocated, which a reader of byte
// ranges reads (one that merges nearby baskets into one read spans them).
//
//   warm_offline_probe <plugin library> <replica_fixture.root> [<ucache command>]
//
// Self-contained, with no server: the origin is a local file (root://local//abs/path), copied
// into a directory the probe makes (under TMPDIR, else /tmp) beside a plug-in conf binding the
// host `local` with recompress = on, and an empty cache. Each run is a process of its own, as
// separate jobs are (the probe runs itself again; the client reads its environment when its
// library loads), and ends with a normal exit, when a job's cache writes are complete. Two
// scenarios, each with its own cache and copy of the file:
//   replica-first: the cold run reads the whole replica region (from the file's original end to
//         the end the handle is shown, in requests of 128 KiB, so every basket is converted from
//         what the origin sends), then the original bytes: the file's first 128 KiB (its header
//         and keys list as the handle's map states them), single and vector reads of the bytes
//         past the header, of the last bytes, and wholly inside relocated baskets past the first
//         128 KiB, one read across three whole baskets of three branches;
//   originals-first: the same reads, the original bytes first: the baskets those reads cover
//         whole are then converted from the copy the cache holds, which must not take away the
//         pages the job asked for;
//   swept (with the ucache command given): the replica-first cold run, then `ucache recompress`:
//         a sweep, which lets go of the originals of what it converts and of nothing the job asked
//         for;
//   direct: the replica-first cold run; after the warm run, a second one with replica_direct_io =
//         on for the job: its replica region is the same bytes, and it read the slot store with
//         direct I/O (unless the file system refuses it).
// In each, every read of the cold run succeeds and the original bytes are the file's; the probe
// checks the cache holds the file's slot store and moves the file away (the origin is gone); the
// warm run makes the same reads (the replica region to the end its handle is shown): every read
// succeeds, the original bytes are the file's, and the file was never opened.
// Every setting keeps its default (the freshness window among them, so the warm open trusts the
// entry the cold one made); every UCACHE_* and XRD_* variable of the caller's environment is
// cleared. Nothing may reach a server.
//
// The fixture (tests/data/make_replica_fixture.C) is a 250377-byte TTree file written with LZMA;
// the ranges below lie in its baskets: Jet_pt 13 [134183, 149519), Jet_eta 13 [149519, 166236),
// x 7 [166236, 170747), Jet_pt 14 [172901, 188189), Jet_eta 14 [188189, 204870), Jet_pt 15
// [210704, 226024), and x 6, event 6 and nJet 5 cover [128207, 134183) before them
// (ucache-tree-dump).
//
// Exit 0: every check passed. 1: a check failed (each printed as "FAIL: ..."; the directory is
// kept for inspection). 3: setup error.
#include <XrdCl/XrdClDefaultEnv.hh>
#include <XrdCl/XrdClFile.hh>
#include <XrdCl/XrdClLog.hh>
#include <XrdCl/XrdClXRootDResponses.hh>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace {

// Every line the client logs. Leaked on purpose: the client deletes its log output at exit, and
// its threads may still be logging then.
struct Lines {
  std::mutex mu;
  std::vector<std::string> all;
};
Lines& lines() {
  static Lines* l = new Lines;
  return *l;
}

class Capture : public XrdCl::LogOut {
public:
  void Write(const std::string& message) override {
    std::lock_guard<std::mutex> g(lines().mu);
    lines().all.push_back(message);
  }
};

int gFails = 0;
void check(bool ok, const std::string& what) {
  std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what.c_str());
  if (!ok)
    ++gFails;
}

bool logged(const char* text) {
  std::lock_guard<std::mutex> g(lines().mu);
  for (const auto& l : lines().all)
    if (l.find(text) != std::string::npos)
      return true;
  return false;
}

// The first line of the client's log that shows a request on its way to a server. "" for none.
std::string networkLine() {
  static const char* const kSigns[] = {"AsyncSock", "Creating new channel", "Unable to resolve",
                                       "[local:"};
  std::lock_guard<std::mutex> g(lines().mu);
  for (const auto& l : lines().all)
    for (const char* s : kSigns)
      if (l.find(s) != std::string::npos)
        return l;
  return "";
}

bool readWhole(const std::string& path, std::string& out) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  out.clear();
  char buf[65536];
  ssize_t n;
  while ((n = ::read(fd, buf, sizeof buf)) > 0)
    out.append(buf, static_cast<size_t>(n));
  ::close(fd);
  return n == 0;
}

bool writeFile(const std::string& path, const std::string& data) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0)
    return false;
  size_t done = 0;
  while (done < data.size()) {
    const ssize_t w = ::write(fd, data.data() + done, data.size() - done);
    if (w <= 0)
      break;
    done += static_cast<size_t>(w);
  }
  return ::close(fd) == 0 && done == data.size();
}

// The cache holds a slot store (a replica) for some file.
bool cacheHasSlotStore(const std::string& cache) {
  DIR* top = ::opendir((cache + "/objects").c_str());
  if (!top)
    return false;
  bool found = false;
  while (const dirent* e = ::readdir(top)) {
    if (e->d_name[0] == '.')
      continue;
    if (DIR* sub = ::opendir((cache + "/objects/" + e->d_name).c_str())) {
      while (const dirent* f = ::readdir(sub)) {
        const size_t n = std::strlen(f->d_name);
        if (n > 6 && std::strcmp(f->d_name + n - 6, ".slots") == 0)
          found = true;
      }
      ::closedir(sub);
    }
  }
  ::closedir(top);
  return found;
}

struct Range {
  uint64_t off;
  uint32_t len;
  const char* what;
};

// Original bytes, read one at a time.
const std::vector<Range> kSingle = {
    {4096, 61440, "the first 64 KiB past the header"},
    {249000, 1377, "the file's last bytes (the tree's original record)"},
    {176200, 8000, "inside Jet_pt basket 14, its pages too"},
    {134183, 36564, "across Jet_pt 13, Jet_eta 13 and x 7, as one merged read"},
};
// Original bytes, in one vector read.
const std::vector<Range> kVector = {
    {189000, 12000, "inside Jet_eta basket 14"},
    {213000, 8000, "inside Jet_pt basket 15"},
    {131072, 3000, "inside x 6, event 6 and nJet 5"},
};

// One job: the replica region in order, then the original bytes; every read must succeed, and the
// original bytes be the file's (`want`).
// The replica region, from the file's original end to the end the handle is shown, in order.
// The replica region, from the file's original end to the end the handle is shown, in order;
// a hash of its bytes is written beside the cache (<run>.hash), for runs to be compared.
void readReplicaRegion(XrdCl::File& f, uint64_t from, uint64_t shown, const std::string& run) {
  uint64_t bad = UINT64_MAX, served = 0, h = 1469598103934665603ull;
  std::vector<char> buf(128 * 1024);
  for (uint64_t off = from; off < shown;) {
    const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(buf.size(), shown - off));
    uint32_t got = 0;
    const XrdCl::XRootDStatus rs = f.Read(off, n, buf.data(), got);
    if (!rs.IsOK() || got != n) {
      bad = off;
      break;
    }
    for (uint32_t i = 0; i < n; i += 8) {
      uint64_t w = 0;
      std::memcpy(&w, buf.data() + i, std::min<uint32_t>(8, n - i));
      h = (h ^ w) * 1099511628211ull;
    }
    served += got;
    off += n;
  }
  check(bad == UINT64_MAX,
        run + ": the replica region reads whole (" + std::to_string(served) + " bytes" +
            (bad == UINT64_MAX ? ")" : ", a read at " + std::to_string(bad) + " failed)"));
  if (const char* cache = ::getenv("UCACHE_DIR")) {
    std::string name = run;
    for (char& c : name)
      if (c == ' ' || c == ',')
        c = '_';
    writeFile(std::string(cache) + "/../" + name + ".hash", std::to_string(h));
  }
}

// The original bytes: the file's first 128 KiB (its header and keys list as the handle's map
// states them: read, not compared), then single and vector reads compared with the file's.
void readOriginalBytes(XrdCl::File& f, const std::string& want, const std::string& run) {
  {
    std::vector<char> b(128 * 1024);
    uint32_t got = 0;
    const XrdCl::XRootDStatus rs = f.Read(0, static_cast<uint32_t>(b.size()), b.data(), got);
    check(rs.IsOK() && got == b.size(), run + ": the file's first 128 KiB, as the map states them" +
                                            (rs.IsOK() ? "" : " -- " + rs.ToStr()));
  }
  for (const Range& r : kSingle) {
    std::vector<char> b(r.len);
    uint32_t got = 0;
    const XrdCl::XRootDStatus rs = f.Read(r.off, r.len, b.data(), got);
    check(rs.IsOK() && got == r.len && std::memcmp(b.data(), want.data() + r.off, r.len) == 0,
          run + ": original bytes " + r.what + ", [" + std::to_string(r.off) + ", +" +
              std::to_string(r.len) + "): the file's" + (rs.IsOK() ? "" : " -- " + rs.ToStr()));
  }
  std::vector<std::vector<char>> bufs;
  bufs.reserve(kVector.size());
  XrdCl::ChunkList chunks;
  uint32_t total = 0;
  for (const Range& r : kVector) {
    bufs.emplace_back(r.len);
    chunks.emplace_back(r.off, r.len, bufs.back().data());
    total += r.len;
  }
  XrdCl::VectorReadInfo* vi = nullptr;
  const XrdCl::XRootDStatus vs = f.VectorRead(chunks, nullptr, vi);
  bool same = vs.IsOK() && vi && vi->GetSize() == total;
  for (size_t i = 0; same && i < kVector.size(); ++i)
    same = std::memcmp(bufs[i].data(), want.data() + kVector[i].off, kVector[i].len) == 0;
  delete vi;
  check(same, run + ": a vector read of original bytes inside relocated baskets: the file's" +
                  (vs.IsOK() ? "" : " -- " + vs.ToStr()));
}

// One job: every read must succeed, and the original bytes be the file's (`want`).
// `originalsFirst`: the original bytes before the replica region (a reader of byte ranges whose
// reads cover whole baskets before those are converted, which then convert from what the cache
// holds).
void job(const std::string& url, const std::string& want, const std::string& run,
         bool originalsFirst) {
  XrdCl::File f;
  const XrdCl::XRootDStatus os = f.Open(url, XrdCl::OpenFlags::Read);
  check(os.IsOK(), run + ": open" + (os.IsOK() ? "" : ": " + os.ToStr()));
  if (!os.IsOK())
    return;
  XrdCl::StatInfo* si = nullptr;
  const XrdCl::XRootDStatus ss = f.Stat(false, si);
  const uint64_t shown = ss.IsOK() && si ? si->GetSize() : 0;
  delete si;
  check(shown > want.size(), run + ": the handle is shown the file's replica layout (" +
                                 std::to_string(shown) + " bytes, the file " +
                                 std::to_string(want.size()) + ")");
  if (originalsFirst) {
    readOriginalBytes(f, want, run);
    readReplicaRegion(f, want.size(), shown, run);
  } else {
    readReplicaRegion(f, want.size(), shown, run);
    readOriginalBytes(f, want, run);
  }
  const XrdCl::XRootDStatus cs = f.Close();
  check(cs.IsOK(), run + ": close" + (cs.IsOK() ? "" : ": " + cs.ToStr()));
}

// A run, in the process the probe started for it.
int runPhase(const std::string& run, const std::string& url, const std::string& fixture,
             bool originalsFirst) {
  XrdCl::Log* log = XrdCl::DefaultEnv::GetLog();
  log->SetOutput(new Capture);
  log->SetLevel(XrdCl::Log::DebugMsg);
  std::string want;
  if (!readWhole(fixture, want)) {
    std::printf("FAIL: %s: cannot read the fixture %s\n", run.c_str(), fixture.c_str());
    return 1;
  }
  job(url, want, run, originalsFirst);
  if (run.rfind("warm", 0) == 0)
    check(!logged("@file://localhost/"), run + ": the file was never opened (the origin is gone)");
  else
    check(logged("@file://localhost/"),
          run + ": the client's log was captured (it holds the local-file access)");
  const std::string net = networkLine();
  check(net.empty(), run + ": nothing was sent to a server" +
                         (net.empty() ? "" : " (the client logged: " + net + ")"));
  if (gFails) { // what the plug-in said, for the diagnosis
    std::lock_guard<std::mutex> g(lines().mu);
    for (const auto& l : lines().all)
      if (l.find("[UCache") != std::string::npos)
        std::printf("  log: %s", l.c_str());
  }
  std::fflush(stdout);
  return gFails ? 1 : 0;
}

bool phase(const std::string& self, const std::string& run, const std::string& url,
           const std::string& fixture, bool originalsFirst) {
  std::fflush(stdout);
  const pid_t pid = ::fork();
  if (pid < 0)
    return false;
  if (pid == 0) {
    ::execl(self.c_str(), self.c_str(), "--phase", run.c_str(), url.c_str(), fixture.c_str(),
            originalsFirst ? "originals-first" : "replica-first", static_cast<char*>(nullptr));
    std::printf("FAIL: %s: cannot run %s again: %s\n", run.c_str(), self.c_str(),
                std::strerror(errno));
    std::fflush(stdout);
    ::_exit(1);
  }
  int st = 0;
  ::waitpid(pid, &st, 0);
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// A counter's total over the cache's processes, from the last record of each one's stats file.
uint64_t statSum(const std::string& cache, const char* key) {
  uint64_t total = 0;
  DIR* d = ::opendir((cache + "/stats").c_str());
  if (!d)
    return 0;
  const std::string want = std::string("\"") + key + "\":";
  while (const dirent* e = ::readdir(d)) {
    const std::string n = e->d_name;
    if (n.size() < 6 || n.compare(n.size() - 6, 6, ".jsonl") != 0 ||
        n.find(".files.") != std::string::npos || n.find(".trace.") != std::string::npos)
      continue;
    std::string all;
    if (!readWhole(cache + "/stats/" + n, all))
      continue;
    while (!all.empty() && all.back() == '\n')
      all.pop_back();
    const std::string last =
        all.substr(all.rfind('\n') == std::string::npos ? 0 : all.rfind('\n') + 1);
    const size_t at = last.find(want);
    if (at != std::string::npos)
      total += std::strtoull(last.c_str() + at + want.size(), nullptr, 10);
  }
  ::closedir(d);
  return total;
}

// Does the cache's file system take direct reads (O_DIRECT, aligned)? macOS's F_NOCACHE always
// does.
bool directReadable(const std::string& cache) {
#if defined(O_DIRECT)
  const std::string probe = cache + "/../direct-probe";
  if (!writeFile(probe, std::string(8192, 'x')))
    return false;
  const int fd = ::open(probe.c_str(), O_RDONLY | O_DIRECT);
  bool ok = false;
  if (fd >= 0) {
    void* p = nullptr;
    if (::posix_memalign(&p, 4096, 4096) == 0) {
      ok = ::pread(fd, p, 4096, 0) == 4096;
      std::free(p);
    }
    ::close(fd);
  }
  ::unlink(probe.c_str());
  return ok;
#else
  (void)cache;
  return true;
#endif
}

// `ucache recompress`, with the environment set up (no terminal: it asks nothing).
bool sweep(const std::string& cli, const std::string& name) {
  std::fflush(stdout);
  const pid_t pid = ::fork();
  if (pid < 0)
    return false;
  if (pid == 0) {
    const int null = ::open("/dev/null", O_RDWR);
    if (null >= 0) {
      ::dup2(null, 0);
      ::dup2(null, 1);
    }
    ::execl(cli.c_str(), cli.c_str(), "recompress", static_cast<char*>(nullptr));
    ::_exit(127);
  }
  int st = 0;
  ::waitpid(pid, &st, 0);
  const bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
  check(ok, name + ": the sweep (ucache recompress) ran");
  return ok;
}

int removeOne(const char* path, const struct ::stat*, int, struct FTW*) {
  return ::remove(path);
}

} // namespace

int main(int argc, char** argv) {
  if (argc == 6 && std::strcmp(argv[1], "--phase") == 0)
    return runPhase(argv[2], argv[3], argv[4], std::strcmp(argv[5], "originals-first") == 0);
  if (argc != 3 && argc != 4) {
    std::fprintf(stderr, "usage: %s <plugin library> <replica_fixture.root> [<ucache command>]\n",
                 argv[0]);
    return 3;
  }
  const std::string cli = argc == 4 ? argv[3] : "";
  char self[PATH_MAX], fixture[PATH_MAX];
  if (!::realpath(argv[0], self) || !::realpath(argv[2], fixture)) {
    std::fprintf(stderr, "warm_offline_probe: SETUP, cannot resolve %s or %s\n", argv[0], argv[2]);
    return 3;
  }
  const char* tmp = ::getenv("TMPDIR");
  std::string base = std::string(tmp && *tmp ? tmp : "/tmp") + "/ucache-warm-offline-XXXXXX";
  std::vector<char> tmpl(base.begin(), base.end());
  tmpl.push_back('\0');
  char real[PATH_MAX];
  if (!::mkdtemp(tmpl.data()) || !::realpath(tmpl.data(), real)) {
    std::fprintf(stderr, "warm_offline_probe: SETUP, cannot make a directory under %s\n",
                 base.c_str());
    return 3;
  }
  const std::string top = real;
  std::string bytes;
  if (!readWhole(fixture, bytes)) {
    std::fprintf(stderr, "warm_offline_probe: SETUP, cannot read %s\n", fixture);
    return 3;
  }
  // The settings keep their defaults, whatever the environment has.
  std::vector<std::string> drop;
  for (char** e = environ; *e; ++e) {
    const std::string kv = *e;
    if (kv.compare(0, 7, "UCACHE_") == 0 || kv.compare(0, 4, "XRD_") == 0)
      drop.push_back(kv.substr(0, kv.find('=')));
  }
  for (const auto& n : drop)
    ::unsetenv(n.c_str());

  bool ok = true;
  for (const int sc : {0, 1, 2, 3}) {
    const bool originalsFirst = sc == 1, swept = sc == 2, direct = sc == 3;
    if (swept && cli.empty())
      continue;
    const std::string name = direct           ? "direct"
                             : swept          ? "swept"
                             : originalsFirst ? "originals-first"
                                              : "replica-first",
                      dir = top + "/" + name, conf = dir + "/conf", cache = dir + "/cache",
                      data = dir + "/data", path = data + "/replica.root";
    if (::mkdir(dir.c_str(), 0755) != 0 || ::mkdir(conf.c_str(), 0755) != 0 ||
        ::mkdir(cache.c_str(), 0755) != 0 || ::mkdir(data.c_str(), 0755) != 0 ||
        !writeFile(path, bytes) ||
        !writeFile(conf + "/ucache.conf", "url = local\nlib = " + std::string(argv[1]) +
                                              "\nenable = true\ndir = " + cache +
                                              "\nrecompress = on\n")) {
      std::fprintf(stderr, "warm_offline_probe: SETUP, cannot prepare %s\n", dir.c_str());
      return 3;
    }
    ::setenv("XRD_PLUGINCONFDIR", conf.c_str(), 1);
    ::setenv("UCACHE_DIR", cache.c_str(), 1);
    std::printf("=== %s\n", name.c_str());
    const std::string url = "root://local/" + path;
    bool sok = phase(self, "cold, " + name, url, fixture, originalsFirst);
    const bool store = cacheHasSlotStore(cache);
    check(store, name + ": the cold run made the file's replica (a slot store in the cache)");
    if (swept)
      sok = sweep(cli, name) && sok;
    // The origin is gone.
    const bool gone = ::rename(path.c_str(), (path + ".gone").c_str()) == 0;
    check(gone, name + ": the file is moved away");
    sok = phase(self, "warm, " + name, url, fixture, originalsFirst) && store && gone && sok;
    if (direct) {
      // replica_direct_io = on, for this job alone: the same bytes, read past the page cache.
      ::setenv("UCACHE_REPLICA_DIRECT_IO", "on", 1);
      sok = phase(self, "warm with direct reads, " + name, url, fixture, false) && sok;
      ::unsetenv("UCACHE_REPLICA_DIRECT_IO");
      std::string a, b;
      const bool same = readWhole(dir + "/warm__direct.hash", a) &&
                        readWhole(dir + "/warm_with_direct_reads__direct.hash", b) && !a.empty() &&
                        a == b;
      check(same, name + ": the replica region read with direct reads is the same bytes (" + a +
                      ", " + b + ")");
      const uint64_t n = statSum(cache, "replica_direct_reads");
      const bool can = directReadable(cache);
      check(!can || n > 0, name + ": the job read the slot store with direct I/O (" +
                               std::to_string(n) + " reads" +
                               (can ? ")" : "; this file system refuses it, read as before)"));
      sok = sok && same && (!can || n > 0);
    }
    ok = sok && ok;
  }
  if (ok) {
    ::nftw(top.c_str(), removeOne, 16, FTW_DEPTH | FTW_PHYS);
    std::printf("ALL PASS\n");
    return 0;
  }
  std::printf("FAILED; the directory is kept: %s\n", top.c_str());
  return 1;
}
