#include "SlotStore.h"

#include "vendor/crc32c.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <random>
#include <sys/file.h>
#include <unistd.h>

namespace ucache {

namespace {

constexpr char kMagic[8] = {'U', 'C', 'S', 'L', 'O', 'T', 'S', '1'};
constexpr char kBlockMagic[8] = {'U', 'S', 'B', 'L', 'O', 'C', 'K', '1'};
constexpr uint64_t kBlockHeader = 64;
constexpr uint64_t kEntry = 24;
constexpr size_t kCodecsMax = 256;
// A header that cannot be read and has not changed for this long is debris of
// a crash during creation, not a creation in progress.
constexpr int64_t kDebrisAgeS = 60;

template <typename T> void put(uint8_t* p, size_t off, T v) { std::memcpy(p + off, &v, sizeof v); }
template <typename T> T get(const uint8_t* p, size_t off) {
  T v;
  std::memcpy(&v, p + off, sizeof v);
  return v;
}

uint64_t alignUp(uint64_t v) { return (v + SlotStore::kAlign - 1) / SlotStore::kAlign * SlotStore::kAlign; }

std::atomic<uint64_t> g_tmpSeq{0};

uint64_t newStoreId() {
  std::random_device rd;
  uint64_t id = (static_cast<uint64_t>(rd()) << 32) ^ rd();
  id ^= static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  id ^= static_cast<uint64_t>(::getpid()) << 17;
  return id ? id : 1;
}

void encodeEntry(const SlotEntry& e, uint8_t* p) {
  std::memset(p, 0, kEntry);
  put<uint32_t>(p, 0, e.slot);
  p[4] = e.kind;
  put<uint64_t>(p, 8, e.off);
  put<uint32_t>(p, 16, e.len);
  put<uint32_t>(p, 20, e.crc);
}

bool decodeEntry(const uint8_t* p, SlotEntry& e) {
  e.slot = get<uint32_t>(p, 0);
  e.kind = p[4];
  e.off = get<uint64_t>(p, 8);
  e.len = get<uint32_t>(p, 16);
  e.crc = get<uint32_t>(p, 20);
  if (e.kind == SlotEntry::kMap)
    return (e.slot & SlotEntry::kMapBit) != 0;
  return (e.kind == SlotEntry::kZstd || e.kind == SlotEntry::kRaw || e.kind == SlotEntry::kKept) &&
         !(e.slot & SlotEntry::kMapBit);
}

} // namespace

std::vector<uint8_t> encodeSlotHeader(const SlotStoreHeader& h) {
  std::vector<uint8_t> b(SlotStore::kHeaderBytes, 0);
  std::memcpy(b.data(), kMagic, 8);
  put<uint32_t>(b.data(), 8, SlotStoreHeader::kFormatVersion);
  put<uint32_t>(b.data(), 12, h.layoutVersion);
  b[16] = h.container;
  b[18] = h.declined ? 1 : 0;
  put<uint32_t>(b.data(), 20, h.nSlots);
  put<uint64_t>(b.data(), 24, h.originSize);
  put<uint64_t>(b.data(), 32, h.originMtime);
  b[40] = h.cksumKind;
  put<uint16_t>(b.data(), 42, h.slotFactor100);
  put<uint32_t>(b.data(), 44, h.originCksum);
  put<uint64_t>(b.data(), 48, h.virtualSize);
  put<uint64_t>(b.data(), 56, h.layoutHash);
  put<uint64_t>(b.data(), 64, h.storeId);
  put<uint64_t>(b.data(), 72, h.blobLen);
  put<uint32_t>(b.data(), 80, h.blobCrc);
  const size_t n = std::min(h.codecs.size(), kCodecsMax);
  put<uint16_t>(b.data(), 84, static_cast<uint16_t>(n));
  std::memcpy(b.data() + 86, h.codecs.data(), n);
  put<uint32_t>(b.data(), SlotStore::kHeaderBytes - 4, crc32c(b.data(), SlotStore::kHeaderBytes - 4));
  return b;
}

bool decodeSlotHeader(const uint8_t* p, size_t n, SlotStoreHeader& h) {
  if (n < SlotStore::kHeaderBytes || std::memcmp(p, kMagic, 8) != 0)
    return false;
  if (get<uint32_t>(p, SlotStore::kHeaderBytes - 4) != crc32c(p, SlotStore::kHeaderBytes - 4))
    return false;
  if (get<uint32_t>(p, 8) != SlotStoreHeader::kFormatVersion)
    return false;
  h.layoutVersion = get<uint32_t>(p, 12);
  h.container = p[16];
  h.declined = p[18] != 0;
  h.nSlots = get<uint32_t>(p, 20);
  h.originSize = get<uint64_t>(p, 24);
  h.originMtime = get<uint64_t>(p, 32);
  h.cksumKind = p[40];
  h.slotFactor100 = get<uint16_t>(p, 42);
  h.originCksum = get<uint32_t>(p, 44);
  h.virtualSize = get<uint64_t>(p, 48);
  h.layoutHash = get<uint64_t>(p, 56);
  h.storeId = get<uint64_t>(p, 64);
  h.blobLen = get<uint64_t>(p, 72);
  h.blobCrc = get<uint32_t>(p, 80);
  const uint16_t cn = get<uint16_t>(p, 84);
  if (cn > kCodecsMax)
    return false;
  h.codecs.assign(reinterpret_cast<const char*>(p + 86), cn);
  return true;
}

uint32_t SlotStore::recordCrcSeed(uint64_t storeId, uint32_t slot, size_t n) {
  uint8_t seed[16];
  put<uint64_t>(seed, 0, storeId);
  put<uint32_t>(seed, 8, slot);
  put<uint32_t>(seed, 12, static_cast<uint32_t>(n));
  return crc32c(0, seed, sizeof seed);
}

uint32_t SlotStore::recordCrc(uint64_t storeId, uint32_t slot, const uint8_t* p, size_t n) {
  return crc32c(recordCrcSeed(storeId, slot, n), p, n);
}

std::string SlotStore::path(const std::string& objectDir, const std::string& hashHex) {
  return objectDir + "/" + hashHex + ".slots";
}

SlotStore::SlotStore(IOBackend& io, int fd, std::string path, SlotStoreHeader hdr,
                     std::vector<uint8_t> blob)
    : io_(io), fd_(fd), path_(std::move(path)), hdr_(std::move(hdr)), blob_(std::move(blob)) {
  readOff_ = alignUp(kHeaderBytes + hdr_.blobLen);
}

SlotStore::~SlotStore() {
  if (fd_ >= 0)
    io_.close(fd_);
  if (const int d = directFd_.load(); d >= 0)
    io_.close(d);
}

int SlotStore::directFd() {
  int d = directFd_.load(std::memory_order_acquire);
  if (d >= 0 || directRefused_.load(std::memory_order_relaxed))
    return d;
  std::lock_guard<std::mutex> g(directMu_);
  d = directFd_.load(std::memory_order_relaxed);
  if (d >= 0 || directRefused_.load(std::memory_order_relaxed))
    return d;
  d = io_.openDirect(path_);
  // The same file as fd_: the path may name a store made since in this one's place.
  struct ::stat a{}, b{};
  if (d >= 0 && (io_.fstat(d, &a) != 0 || io_.fstat(fd_, &b) != 0 || a.st_dev != b.st_dev ||
                 a.st_ino != b.st_ino)) {
    io_.close(d);
    d = -1;
  }
  if (d < 0) {
    directRefused_.store(true, std::memory_order_relaxed);
    return -1;
  }
  directFd_.store(d, std::memory_order_release);
  return d;
}

int64_t SlotStore::preadDirect(int fd, uint8_t* buf, uint64_t want, uint64_t off) {
  uint64_t done = 0;
  while (done < want) {
    const int64_t n = io_.pread(fd, buf + done, want - done, off + done);
    if (n == -EINTR)
      continue;
    if (n < 0)
      return done ? static_cast<int64_t>(done) : n;
    if (n == 0)
      break;
    done += static_cast<uint64_t>(n);
    if (done % kDirectAlign)
      break; // short of an aligned end: the file's end
  }
  return static_cast<int64_t>(done);
}

namespace {

enum class Read { kOk, kAbsent, kUnusable, kNewer };

// A header in a format newer than this build's: the magic, and a version above
// ours at offset 8 (every format keeps both where they are).
bool newerFormat(const uint8_t* p, size_t n) {
  return n >= 12 && std::memcmp(p, kMagic, 8) == 0 &&
         get<uint32_t>(p, 8) > SlotStoreHeader::kFormatVersion;
}

// Header and layout blob of an open store.
Read readHeadAndBlob(IOBackend& io, int fd, SlotStoreHeader& h, std::vector<uint8_t>& blob) {
  std::vector<uint8_t> b(SlotStore::kHeaderBytes);
  const int64_t got = io.preadFull(fd, b.data(), b.size(), 0);
  if (got >= 12 && newerFormat(b.data(), static_cast<size_t>(got)))
    return Read::kNewer;
  if (got != static_cast<int64_t>(b.size()) || !decodeSlotHeader(b.data(), b.size(), h))
    return Read::kUnusable;
  blob.resize(h.blobLen);
  if (h.blobLen &&
      (io.preadFull(fd, blob.data(), blob.size(), SlotStore::kHeaderBytes) !=
           static_cast<int64_t>(blob.size()) ||
       crc32c(blob.data(), blob.size()) != h.blobCrc))
    return Read::kUnusable;
  return Read::kOk;
}

bool isDebris(IOBackend& io, int fd) {
  struct ::stat st;
  if (io.fstat(fd, &st) != 0)
    return false;
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const int64_t nowS = std::chrono::duration_cast<std::chrono::seconds>(now).count();
  return nowS - static_cast<int64_t>(statMtime(st).tv_sec) > kDebrisAgeS;
}

} // namespace

std::shared_ptr<SlotStore> SlotStore::open(IOBackend& io, const std::string& objectDir,
                                           const std::string& hashHex, bool readOnly) {
  const std::string p = path(objectDir, hashHex);
  int fd = io.open(p, (readOnly ? O_RDONLY : O_RDWR) | O_CLOEXEC, 0);
  if (fd < 0)
    return nullptr;
  SlotStoreHeader h;
  std::vector<uint8_t> blob;
  if (readHeadAndBlob(io, fd, h, blob) != Read::kOk) {
    io.close(fd);
    return nullptr;
  }
  auto s = std::shared_ptr<SlotStore>(new SlotStore(io, fd, p, std::move(h), std::move(blob)));
  return s;
}

std::shared_ptr<SlotStore> SlotStore::openOrCreate(IOBackend& io, const std::string& objectDir,
                                                   const std::string& hashHex, SlotStoreHeader want,
                                                   const std::vector<uint8_t>& blob, bool& created,
                                                   std::string& err) {
  created = false;
  if (int rc = io.mkdirs(objectDir, 0700); rc < 0) {
    err = std::string("cannot create ") + objectDir + ": " + std::strerror(-rc);
    return nullptr;
  }
  const std::string p = path(objectDir, hashHex);
  for (int attempt = 0; attempt < 3; ++attempt) {
    int fd = io.open(p, O_RDWR | O_CLOEXEC, 0);
    if (fd >= 0) {
      SlotStoreHeader h;
      std::vector<uint8_t> b;
      const Read r = readHeadAndBlob(io, fd, h, b);
      if (r == Read::kOk)
        return std::shared_ptr<SlotStore>(new SlotStore(io, fd, p, std::move(h), std::move(b)));
      if (r == Read::kNewer) {
        io.close(fd);
        err = "a newer uCache made its store; left in place";
        return nullptr;
      }
      const bool debris = isDebris(io, fd);
      io.close(fd);
      if (!debris) {
        err = "store being written by another process";
        return nullptr;
      }
      io.unlink(p); // a creation that died, or an older format this build replaces
      continue;
    }
    if (fd != -ENOENT) {
      err = std::string("cannot open ") + p + ": " + std::strerror(-fd);
      return nullptr;
    }
    // Create: header and layout in a private file, then link() it into place
    // -- which fails if someone else got there first, so the store never
    // exists without its header and layout.
    want.storeId = newStoreId();
    want.blobLen = blob.size();
    want.blobCrc = crc32c(blob.data(), blob.size());
    const std::string tmp = p + ".tmp." + std::to_string(::getpid()) + "." +
                            std::to_string(g_tmpSeq.fetch_add(1));
    int tfd = io.open(tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (tfd < 0) {
      err = std::string("cannot create ") + tmp + ": " + std::strerror(-tfd);
      return nullptr;
    }
    const auto hb = encodeSlotHeader(want);
    bool ok = io.pwriteFull(tfd, hb.data(), hb.size(), 0) == static_cast<int64_t>(hb.size());
    if (ok && !blob.empty())
      ok = io.pwriteFull(tfd, blob.data(), blob.size(), kHeaderBytes) ==
           static_cast<int64_t>(blob.size());
    if (!ok || io.fdatasync(tfd) != 0) {
      io.close(tfd);
      io.unlink(tmp);
      err = "cannot write the store's header and layout";
      return nullptr;
    }
    const int lrc = io.link(tmp, p);
    io.unlink(tmp);
    if (lrc == -EEXIST) {
      io.close(tfd);
      continue; // someone else created it: use theirs
    }
    if (lrc < 0) {
      io.close(tfd);
      err = std::string("cannot link ") + p + ": " + std::strerror(-lrc);
      return nullptr;
    }
    created = true;
    return std::shared_ptr<SlotStore>(new SlotStore(io, tfd, p, want, blob));
  }
  err = "store creation raced repeatedly";
  return nullptr;
}

bool SlotStore::serving(IOBackend& io, const std::string& objectDir, const std::string& hashHex) {
  int fd = io.open(path(objectDir, hashHex), O_RDONLY | O_CLOEXEC, 0);
  if (fd < 0)
    return false;
  std::vector<uint8_t> b(kHeaderBytes);
  SlotStoreHeader h;
  const int64_t got = io.preadFull(fd, b.data(), b.size(), 0);
  const bool ok = (got >= 12 && newerFormat(b.data(), static_cast<size_t>(got))) ||
                  (got == static_cast<int64_t>(b.size()) &&
                   decodeSlotHeader(b.data(), b.size(), h) && !h.declined);
  io.close(fd);
  return ok;
}

bool SlotStore::newer(IOBackend& io, const std::string& objectDir, const std::string& hashHex) {
  int fd = io.open(path(objectDir, hashHex), O_RDONLY | O_CLOEXEC, 0);
  if (fd < 0)
    return false;
  uint8_t b[12];
  const bool n = io.preadFull(fd, b, sizeof b, 0) == static_cast<int64_t>(sizeof b) &&
                 newerFormat(b, sizeof b);
  io.close(fd);
  return n;
}

bool SlotStore::holdsRecords(IOBackend& io, const std::string& objectDir,
                             const std::string& hashHex) {
  int fd = io.open(path(objectDir, hashHex), O_RDONLY | O_CLOEXEC, 0);
  if (fd < 0)
    return false;
  std::vector<uint8_t> b(kHeaderBytes);
  SlotStoreHeader h;
  struct ::stat st;
  bool ok = io.preadFull(fd, b.data(), b.size(), 0) == static_cast<int64_t>(b.size()) &&
            decodeSlotHeader(b.data(), b.size(), h) && !h.declined && io.fstat(fd, &st) == 0;
  if (ok) {
    const uint64_t layoutEnd = (kHeaderBytes + h.blobLen + kAlign - 1) / kAlign * kAlign;
    ok = static_cast<uint64_t>(st.st_size) > layoutEnd;
  }
  io.close(fd);
  return ok;
}

void SlotStore::drop(IOBackend& io, const std::string& objectDir, const std::string& hashHex) {
  io.unlink(path(objectDir, hashHex));
}

bool SlotStore::dropIfCurrent() {
  std::unique_lock<std::mutex> g(mu_, std::try_to_lock);
  if (!g.owns_lock() || io_.flock(fd_, LOCK_EX | LOCK_NB) != 0)
    return false;
  // A commit waiting for the lock sees the file unlinked once it has it.
  struct ::stat st, sp;
  const bool same = io_.fstat(fd_, &st) == 0 && st.st_nlink > 0 && io_.stat(path_, &sp) == 0 &&
                    st.st_ino == sp.st_ino && st.st_dev == sp.st_dev;
  if (same)
    io_.unlink(path_);
  io_.flock(fd_, LOCK_UN);
  return same;
}

std::vector<SlotEntry> SlotStore::readBlocks(uint64_t end) {
  std::vector<SlotEntry> out;
  uint64_t pos = readOff_;
  uint8_t h[kBlockHeader];
  while (pos + kBlockHeader <= end) {
    const bool okHdr = io_.preadFull(fd_, h, kBlockHeader, pos) == static_cast<int64_t>(kBlockHeader) &&
                       std::memcmp(h, kBlockMagic, 8) == 0 &&
                       get<uint64_t>(h, 8) == hdr_.storeId &&
                       get<uint32_t>(h, 60) == crc32c(h, 60);
    const uint64_t blockLen = okHdr ? get<uint64_t>(h, 16) : 0;
    const uint32_t n = okHdr ? get<uint32_t>(h, 24) : 0;
    if (okHdr && blockLen >= kBlockHeader && blockLen < (1ull << 40))
      claimedEnd_ = std::max(claimedEnd_, pos + blockLen);
    if (!okHdr || blockLen < kBlockHeader + static_cast<uint64_t>(n) * kEntry ||
        pos + blockLen > end) {
      // Not a block: debris of a commit that died (we hold a lock no writer
      // holds, so nothing is being written). The next block starts on a later
      // boundary.
      pos += kAlign;
      continue;
    }
    std::vector<uint8_t> ents(static_cast<size_t>(n) * kEntry);
    if (n && (io_.preadFull(fd_, ents.data(), ents.size(), pos + kBlockHeader) !=
                  static_cast<int64_t>(ents.size()) ||
              crc32c(ents.data(), ents.size()) != get<uint32_t>(h, 28))) {
      pos += kAlign;
      continue;
    }
    for (uint32_t i = 0; i < n; ++i) {
      SlotEntry e;
      if (decodeEntry(ents.data() + i * kEntry, e) &&
          (e.kind == SlotEntry::kKept || (e.off >= pos && e.off + e.len <= pos + blockLen)))
        out.push_back(e);
    }
    pos = alignUp(pos + blockLen);
  }
  readOff_ = std::max(readOff_, pos);
  return out;
}

std::vector<SlotEntry> SlotStore::refresh(bool wait) {
  // Without `wait`, never queue behind this process's own commit either: it
  // holds mu_ while it waits for the file lock another process may hold.
  std::unique_lock<std::mutex> g(mu_, std::defer_lock);
  if (wait)
    g.lock();
  else if (!g.try_lock())
    return {};
  struct ::stat st;
  if (io_.fstat(fd_, &st) != 0 || static_cast<uint64_t>(st.st_size) < readOff_ + kBlockHeader)
    return {};
  if (io_.flock(fd_, wait ? LOCK_SH : (LOCK_SH | LOCK_NB)) != 0)
    return {}; // a commit is running: its entries come next time
  std::vector<SlotEntry> out;
  if (io_.fstat(fd_, &st) == 0)
    out = readBlocks(static_cast<uint64_t>(st.st_size));
  io_.flock(fd_, LOCK_UN);
  return out;
}

bool SlotStore::lockedCurrent(struct ::stat& st, std::vector<SlotEntry>& others, int64_t& rc) {
  // The path must still name this file: a dropped or replaced store takes no
  // more records.
  struct ::stat sp;
  if (io_.fstat(fd_, &st) != 0 || st.st_nlink == 0 || io_.stat(path_, &sp) != 0 ||
      st.st_ino != sp.st_ino || st.st_dev != sp.st_dev) {
    rc = -ESTALE;
    return false;
  }
  others = readBlocks(static_cast<uint64_t>(st.st_size));
  return true;
}

namespace {
struct Unlock {
  IOBackend& io;
  int fd;
  ~Unlock() { io.flock(fd, LOCK_UN); }
};
} // namespace

int64_t SlotStore::commit(std::vector<SlotRecord>& recs,
                          const std::function<void(const std::vector<SlotEntry>&)>& onOthers,
                          const std::function<bool(uint32_t)>& taken, bool fsync,
                          std::vector<SlotEntry>& committed) {
  committed.clear();
  if (hdr_.declined)
    return -EINVAL;
  std::lock_guard<std::mutex> g(mu_);
  if (int rc = io_.flock(fd_, LOCK_EX); rc != 0)
    return rc;
  Unlock unlock{io_, fd_};
  struct ::stat st;
  std::vector<SlotEntry> others;
  int64_t rc = 0;
  if (!lockedCurrent(st, others, rc))
    return rc;
  if (onOthers && !others.empty())
    onOthers(others);

  std::vector<const SlotRecord*> write;
  for (const auto& r : recs)
    if (!taken || !taken(r.slot))
      write.push_back(&r);
  if (write.empty())
    return 0;
  return writeBlock(write, st, fsync, committed);
}

int64_t SlotStore::commitBuilt(const std::function<void(const std::vector<SlotEntry>&)>& onOthers,
                               const std::function<bool(SlotRecord&)>& build, bool fsync,
                               SlotEntry& committed) {
  committed = SlotEntry();
  if (hdr_.declined)
    return -EINVAL;
  std::lock_guard<std::mutex> g(mu_);
  if (int rc = io_.flock(fd_, LOCK_EX); rc != 0)
    return rc;
  Unlock unlock{io_, fd_};
  struct ::stat st;
  std::vector<SlotEntry> others;
  int64_t rc = 0;
  if (!lockedCurrent(st, others, rc))
    return rc;
  if (onOthers && !others.empty())
    onOthers(others);
  SlotRecord r;
  if (!build(r))
    return 0;
  std::vector<SlotEntry> out;
  const int64_t w = writeBlock({&r}, st, fsync, out);
  if (w >= 0 && out.size() == 1)
    committed = out[0];
  return w;
}

int64_t SlotStore::writeBlock(const std::vector<const SlotRecord*>& write, const struct ::stat& st,
                              bool fsync, std::vector<SlotEntry>& committed) {
  uint64_t dataLen = 0;
  for (const SlotRecord* r : write)
    dataLen += r->bytes.size();
  // Past everything anyone has written or claimed: the file's end, the blocks
  // read, and the extent of any block cut short (a crash without fsync can
  // leave a header whose records never landed).
  const uint64_t base = alignUp(
      std::max({static_cast<uint64_t>(st.st_size), readOff_, claimedEnd_}));
  const uint32_t n = static_cast<uint32_t>(write.size());
  const uint64_t blockLen = kBlockHeader + n * kEntry + dataLen;
  std::vector<uint8_t> blk(blockLen, 0);
  uint64_t at = kBlockHeader + n * kEntry;
  for (uint32_t i = 0; i < n; ++i) {
    const SlotRecord& r = *write[i];
    SlotEntry e;
    e.slot = r.slot;
    e.kind = r.kind;
    if (r.kind != SlotEntry::kKept) {
      e.off = base + at;
      e.len = static_cast<uint32_t>(r.bytes.size());
      e.crc = recordCrc(hdr_.storeId, r.slot, r.bytes.data(), r.bytes.size());
      std::memcpy(blk.data() + at, r.bytes.data(), r.bytes.size());
      at += r.bytes.size();
    }
    encodeEntry(e, blk.data() + kBlockHeader + i * kEntry);
    committed.push_back(e);
  }
  std::memcpy(blk.data(), kBlockMagic, 8);
  put<uint64_t>(blk.data(), 8, hdr_.storeId);
  put<uint64_t>(blk.data(), 16, blockLen);
  put<uint32_t>(blk.data(), 24, n);
  put<uint32_t>(blk.data(), 28, crc32c(blk.data() + kBlockHeader, n * kEntry));
  put<uint32_t>(blk.data(), 60, crc32c(blk.data(), 60));
  const int64_t w = io_.pwriteFull(fd_, blk.data(), blk.size(), base);
  if (w != static_cast<int64_t>(blk.size())) {
    committed.clear();
    return w < 0 ? w : -EIO; // a torn block is stepped over by every reader
  }
  if (fsync)
    io_.fdatasync(fd_);
  readOff_ = alignUp(base + blockLen);
  claimedEnd_ = std::max(claimedEnd_, base + blockLen);
  return static_cast<int64_t>(dataLen);
}

bool SlotStore::readRecord(const SlotEntry& e, std::vector<uint8_t>& out) {
  if (e.kind == SlotEntry::kKept)
    return false;
  out.resize(e.len);
  if (io_.preadFull(fd_, out.data(), e.len, e.off) != static_cast<int64_t>(e.len))
    return false;
  return recordCrc(hdr_.storeId, e.slot, out.data(), out.size()) == e.crc;
}

namespace {

// The thread's aligned buffer for direct reads, at least `n` bytes. Kept for the thread's life
// (never freed: a pool thread may outlive everything else at exit).
uint8_t* directBuffer(uint64_t n) {
  static thread_local uint8_t* buf = nullptr;
  static thread_local uint64_t len = 0;
  if (n > len) {
    void* p = nullptr;
    const uint64_t want = std::max<uint64_t>(n, kMaxCoalescedRead + 2 * kDirectAlign);
    if (::posix_memalign(&p, kDirectAlign, want) != 0)
      return nullptr;
    std::free(buf);
    buf = static_cast<uint8_t*>(p);
    len = want;
  }
  return buf;
}

// Copy `n` bytes to `dst` and go on with the CRC `crc` over them, a piece at a time, so the check
// reads what the copy has just written, from the processor's cache.
uint32_t copyAndCrc(uint32_t crc, uint8_t* dst, const uint8_t* src, size_t n) {
  constexpr size_t kPiece = 2 * 3 * 8192; // two of the CRC's blocks of three parts
  for (size_t done = 0; done < n;) {
    const size_t k = std::min(kPiece, n - done);
    std::memcpy(dst + done, src + done, k);
    crc = crc32c(crc, dst + done, k);
    done += k;
  }
  return crc;
}

} // namespace

uint64_t SlotStore::readRecordsInto(const std::vector<SlotEntry>& es,
                                    const std::vector<uint8_t*>& dest, std::vector<char>& ok,
                                    uint64_t maxRun, uint64_t maxGap,
                                    const std::function<void(uint64_t, uint64_t, bool)>& onRead) {
  const size_t n = es.size();
  ok.assign(n, 0);
  std::vector<size_t> ord;
  ord.reserve(n);
  for (size_t i = 0; i < n; ++i)
    if (es[i].kind != SlotEntry::kKept && es[i].len && dest[i])
      ord.push_back(i);
  std::sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return es[a].off < es[b].off; });
  // At most this many buffers in one call (POSIX promises 16; Linux and macOS take 1024).
  constexpr size_t kMaxIov = 1024;
  std::unique_ptr<uint8_t[]> gap; // the bytes between two records of a run: read, never used
  uint64_t gapLen = 0;
  std::vector<struct iovec> iov;
  uint64_t failed = 0;
  for (size_t k = 0; k < ord.size();) {
    const SlotEntry& first = es[ord[k]];
    const uint64_t start = first.off;
    uint64_t end = first.off + first.len;
    iov.clear();
    iov.push_back({dest[ord[k]], first.len});
    size_t j = k + 1;
    for (; j < ord.size() && iov.size() + 2 <= kMaxIov; ++j) {
      const SlotEntry& e = es[ord[j]];
      // Overlapping or repeated offsets are not merged: each is read on its own.
      if (e.off < end || e.off - end > maxGap || e.off + e.len - start > maxRun)
        break;
      if (e.off > end) {
        if (e.off - end > gapLen) {
          gapLen = std::max<uint64_t>(e.off - end, maxGap);
          gap.reset(new uint8_t[gapLen]);
        }
        iov.push_back({gap.get(), e.off - end});
      }
      iov.push_back({dest[ord[j]], e.len});
      end = e.off + e.len;
    }
    const uint64_t len = end - start;
    auto t0 = std::chrono::steady_clock::now();
    auto since = [&t0] {
      return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::steady_clock::now() - t0)
                                       .count());
    };
    if (direct_.load(std::memory_order_relaxed)) {
      // The run's aligned span, into the thread's aligned buffer; each record copied out and
      // checked in one pass. Refused by the file system (-EINVAL at the first read): read as
      // before.
      const uint64_t a = start / kDirectAlign * kDirectAlign;
      const uint64_t b = (end + kDirectAlign - 1) / kDirectAlign * kDirectAlign;
      const int dfd = directFd();
      uint8_t* buf = dfd >= 0 ? directBuffer(b - a) : nullptr;
      if (buf) {
        const int64_t got = preadDirect(dfd, buf, b - a, a);
        if (got == -EINVAL) {
          // the file system takes no direct reads: this run and every later one read as before
          directRefused_.store(true, std::memory_order_relaxed);
        } else {
          if (onRead)
            onRead(since(), b - a, true);
          if (got < static_cast<int64_t>(end - a)) {
            ++failed;
          } else {
            for (size_t m = k; m < j; ++m) {
              const size_t i = ord[m];
              ok[i] = copyAndCrc(recordCrcSeed(hdr_.storeId, es[i].slot, es[i].len), dest[i],
                                 buf + (es[i].off - a), es[i].len) == es[i].crc
                          ? 1
                          : 0;
            }
          }
          k = j;
          continue;
        }
        t0 = std::chrono::steady_clock::now();
      }
    }
    const bool got = io_.preadvFull(fd_, iov.data(), static_cast<int>(iov.size()), start) ==
                     static_cast<int64_t>(len);
    if (onRead)
      onRead(since(), len, false);
    if (!got) {
      ++failed;
    } else {
      for (size_t m = k; m < j; ++m) {
        const size_t i = ord[m];
        ok[i] = recordCrc(hdr_.storeId, es[i].slot, dest[i], es[i].len) == es[i].crc ? 1 : 0;
      }
    }
    k = j;
  }
  return failed;
}

bool SlotStore::readBlob(std::vector<uint8_t>& out) {
  out.resize(hdr_.blobLen);
  return io_.preadFull(fd_, out.data(), out.size(), kHeaderBytes) ==
             static_cast<int64_t>(out.size()) &&
         crc32c(out.data(), out.size()) == hdr_.blobCrc;
}

bool SlotStore::readHead(const SlotEntry& e, uint8_t* out, size_t n) {
  if (e.kind == SlotEntry::kKept || n > e.len)
    return false;
  return io_.preadFull(fd_, out, n, e.off) == static_cast<int64_t>(n);
}

uint64_t SlotStore::fileBytes() {
  struct ::stat st;
  return io_.fstat(fd_, &st) == 0 ? static_cast<uint64_t>(st.st_size) : 0;
}

} // namespace ucache
