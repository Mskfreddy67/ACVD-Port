// HLE: sys_fs (cellFs*) and LV2 file syscalls 801-834, both on top of rt::vfs.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <span>

#include "runtime/config.h"
#include "runtime/hle.h"
#include "runtime/lv2/lv2.h"
#include "runtime/ppu_thread.h"
#include "runtime/sdata.h"
#include "runtime/vfs.h"

namespace rt {
namespace lv2 { void sleep_us(u64 us); }
s32 sdata_open_by_fd(u32 fd, u64 offset, u32* out_fd);

#pragma pack(push, 4)
struct CellFsStat {
  bes32 mode, uid, gid;
  bes64 atime, mtime, ctime;
  be64 size, blksize;
};
#pragma pack(pop)
static_assert(sizeof(CellFsStat) == 52);
struct CellFsDirent {
  u8 d_type, d_namlen;
  char d_name[256];
};

namespace {

// ---- asynchronous I/O (cellFsAio*): one worker thread performs requests in order and calls the
// guest completion callback func(aio, error, id, transferred) ----
struct CellFsAio {
  be32 fd, pad;
  be64 offset;
  be32 buf, pad2;
  be64 size, user_data;
};
static_assert(sizeof(CellFsAio) == 0x28);
struct AioReq {
  bool write;
  s32 id;
  u32 aio, func;
};
std::mutex g_aio_mu;
std::condition_variable g_aio_cv;
std::deque<AioReq> g_aio_q;
bool g_aio_started = false;
s32 g_aio_next = 0;

void aio_worker(ppu::Context& ctx) {
  for (;;) {
    AioReq r;
    {
      std::unique_lock lk(g_aio_mu);
      g_aio_cv.wait(lk, [] { return !g_aio_q.empty(); });
      r = g_aio_q.front();
      g_aio_q.pop_front();
    }
    const CellFsAio* a = gp<CellFsAio>(r.aio);
    u64 done = 0;
    u32 fd = a->fd, buf = a->buf;
    u64 off = a->offset, size = a->size;
    s32 err = r.write ? vfs::pwrite(fd, off, ppu::mem() + buf, size, &done) : vfs::pread(fd, off, ppu::mem() + buf, size, &done);
    LOG_D("fs", "aio %s #%d fd %u off 0x%llx size 0x%llx -> 0x%x (0x%llx bytes)", r.write ? "write" : "read", r.id, fd,
          (unsigned long long)off, (unsigned long long)size, u32(err), (unsigned long long)done);
    hle::call_guest(ctx, r.func, {r.aio, u64(s64(err)), u64(s64(r.id)), done});
  }
}

s32 cellFsAioInit(u32 mount_point) {
  std::string mp = read_cstr(mount_point);
  std::lock_guard lk(g_aio_mu);
  if (!g_aio_started) {
    g_aio_started = true;
    thread_create_host("_cellFsAio", 1000, 0x10000, aio_worker);
  }
  LOG_I("fs", "cellFsAioInit('%s')", mp.c_str());
  return CELL_OK;
}
s32 cellFsAioFinish(u32 mount_point) { return CELL_OK; }
s32 aio_submit(bool write, u32 aio, Ptr<bes32> id, u32 func) {
  if (!aio || !id || !func) return CELL_EFAULT;
  std::lock_guard lk(g_aio_mu);
  if (!g_aio_started) return CELL_ENXIO;
  s32 x = ++g_aio_next;
  *id = x;
  g_aio_q.push_back({write, x, aio, func});
  g_aio_cv.notify_one();
  return CELL_OK;
}
s32 cellFsAioRead(u32 aio, Ptr<bes32> id, u32 func) { return aio_submit(false, aio, id, func); }
s32 cellFsAioWrite(u32 aio, Ptr<bes32> id, u32 func) { return aio_submit(true, aio, id, func); }

void put_stat(Ptr<CellFsStat> sb, const vfs::Stat& st, bool disc) {
  s32 mode = st.is_dir ? (0040000 | 0777) : (0100000 | 0666);
  if (st.readonly || disc) mode &= ~0222;
  sb->mode = mode;
  sb->uid = 0;
  sb->gid = 0;
  sb->atime = st.atime;
  sb->mtime = st.mtime;
  sb->ctime = st.ctime;
  sb->size = st.size;
  sb->blksize = disc ? 2048 : 4096;
}

bool is_disc(const std::string& p) {
  vfs::Resolved r;
  return vfs::resolve(p, r) && !r.writable;
}

// cellFsSdataOpen, or an open whose 8-byte argument asks for SDATA ({0x180, 0x10}): LV2 serves the
// decrypted contents of an SDATA file (sdata.h). The decrypted copy is written once to
// <prepared>/sdata/<name>.<encrypted size>.dec and opened read-only; a file that is not SDATA
// opens as it is.
std::mutex g_sdata_mu;
// FNV-1a 64 of the guest path: same-named SDATs in different directories get different cache files.
std::string path_hash(const std::string& p) {
  u64 h = 0xcbf29ce484222325ull;
  for (unsigned char ch : p) h = (h ^ ch) * 0x100000001b3ull;
  char b[17];
  std::snprintf(b, sizeof b, "%016llx", (unsigned long long)h);
  return b;
}
s32 sdata_open(const std::string& p, s32 flags, u32* fd) {
  namespace fs = std::filesystem;
  if ((flags & 3) != 0) return CELL_EINVAL;  // read-only
  vfs::Resolved r;
  if (!vfs::resolve(p, r)) return CELL_ENOENT;
  std::ifstream in(r.host, std::ios::binary);
  if (!in) return vfs::open(p, flags, fd);
  std::vector<u8> enc((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (!sdata::is_sdata(enc.data(), enc.size())) return vfs::open(p, flags, fd);
  fs::path dir = fs::path(cfg().prepared) / "sdata";
  fs::path dec = dir / (r.host.filename().string() + "." + path_hash(p) + "." + std::to_string(enc.size()) + ".dec");
  {
    std::lock_guard lk(g_sdata_mu);
    std::error_code ec;
    if (!fs::exists(dec, ec)) {
      std::vector<u8> plain;
      std::string err;
      if (!sdata::decrypt(enc, plain, err)) {
        LOG_E("fs", "SDATA %s: %s", p.c_str(), err.c_str());
        return CELL_EIO;
      }
      fs::create_directories(dir, ec);
      fs::path tmp = dec;
      tmp += ".tmp";
      {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char*>(plain.data()), std::streamsize(plain.size()));
        if (!o) {
          LOG_E("fs", "SDATA %s: cannot write %s", p.c_str(), tmp.string().c_str());
          return CELL_EIO;
        }
      }
      fs::rename(tmp, dec, ec);
      if (ec) {
        LOG_E("fs", "SDATA %s: cannot write %s", p.c_str(), dec.string().c_str());
        return CELL_EIO;
      }
      LOG_I("fs", "SDATA %s: decrypted 0x%llx bytes to %s", p.c_str(), (unsigned long long)plain.size(), dec.string().c_str());
    }
  }
  return vfs::open_host(p, dec, fd);
}
bool sdata_arg(u32 arg, u64 size) { return arg && size == 8 && gp<be32>(arg)[0] == 0x180u; }

s32 cellFsOpen(u32 path, s32 flags, Ptr<be32> fd, u32 arg, u64 size) {
  if (!path || !fd) return CELL_EFAULT;
  std::string p = read_cstr(path);
  u32 f = 0;
  s32 r = sdata_arg(arg, size) ? sdata_open(p, flags, &f) : vfs::open(p, flags, &f);
  if (r == CELL_OK) *fd = f;
  LOG_I("fs", "cellFsOpen('%s', 0x%x) -> 0x%x fd %u", p.c_str(), flags, u32(r), f);
  return r;
}
// ---- PS3 HDD read timing (RPCS3 PR #19593 "Emulate HDD Read Speed", lv2_file::schedule_read) ----
// Reads of /dev_hdd0 and /dev_hdd1 files take as long as on the console's HDD: 63 MiB/s, 70 us per request, a seek
// (13 ms hdd0, 10 ms hdd1) unless the read continues the previous one within 1 MiB of read-ahead, UFS indirect-block
// lookups (11.1 ms) for hdd0 blocks past the first 12, an LRU of recently read 64 KiB blocks that costs no seek, and
// one queue (busy_until) for all readers. Why: ACVD streams FMOD sound banks from the installed bind archive
// (/dev_hdd0/game/BLUS31194_INSTALL); at host speed the new banks are allocated before the audio worker frees the old
// ones and the game panics in MOFmodCallback.cpp(800) ("memory allocation failed in the FMOD callback", MaxFree <
// allocSize) and writes to 0 (W1 round 24, run 20261213-015935; RPCS3 issue 13546). ACVD_HDD_TIMING=0 turns it off.
struct HddBlock {
  std::string path;
  u64 offset = 0, age = 0;
};
struct HddState {
  std::mutex mu;
  u64 busy_until = 0;
  std::array<HddBlock, 96> cache;  // hdd0: [0, 32), hdd1: [32, 96)
  std::array<HddBlock, 24> lookup;
  u64 age = 0;
  std::string last_path;
  u64 last_end_offset = 0, last_end_time = 0;
};
HddState g_hdd;

bool hdd_timing_on() {
  static const bool on = [] {
    const char* e = std::getenv("ACVD_HDD_TIMING");
    bool v = !(e && e[0] == '0');
    LOG_I("fs", "PS3 HDD read timing %s (ACVD_HDD_TIMING)", v ? "on" : "off");
    return v;
  }();
  return on;
}

// When a read of `size` bytes at file `offset`, issued at `start` (system time, us), completes.
u64 hdd_schedule_read(const std::string& path, bool hdd0, u64 size, u64 start, u64 offset) {
  if (!size) return 0;
  constexpr u64 kRate = 63'000 * 1024, kBlock = 0x10000, kReadAhead = 0x100000;
  u64 duration = 70 + size * 1'000'000 / kRate;
  std::lock_guard lk(g_hdd.mu);
  std::span<HddBlock> cache(g_hdd.cache.data() + (hdd0 ? 0 : 32), hdd0 ? 32 : 64);
  std::span<HddBlock> lookup(g_hdd.lookup);
  auto find = [&](std::span<HddBlock> e, u64 block) {
    return std::find_if(e.begin(), e.end(), [&](const HddBlock& b) { return b.age && b.offset == block && b.path == path; });
  };
  auto touch = [&](std::span<HddBlock> e, u64 block) {
    auto it = find(e, block);
    if (it == e.end()) {
      it = std::min_element(e.begin(), e.end(), [](const HddBlock& a, const HddBlock& b) { return a.age < b.age; });
      it->path = path;
      it->offset = block;
    }
    it->age = ++g_hdd.age;
  };
  const u64 first = offset & ~(kBlock - 1), last = (offset + size - 1) & ~(kBlock - 1);
  u64 first_missing = ~0ull;
  for (u64 block = first; block <= last; block += kBlock) {
    if (find(cache, block) == cache.end()) {
      if (first_missing == ~0ull) first_missing = std::max(block, offset);
      if (hdd0 && block >= 12 * 0x4000) {  // UFS: indirect blocks locate data past the first 12 blocks
        u64 missing[3] = {}, n = 0, index = (block / 0x4000 - 12) / 2048;
        for (u64 level = 1; level <= 3; ++level) {
          const u64 key = (1ull << 63) | (index << 2) | level;
          if (find(lookup, key) != lookup.end()) {
            touch(lookup, key);
            break;
          }
          missing[n++] = key;
          if (!index) break;
          index = (index - 1) / 2048;
        }
        while (n) {
          touch(lookup, missing[--n]);
          duration += 11'111;
        }
      }
      if (hdd0) touch(lookup, block);
    }
    touch(cache, block);
  }
  const bool cached = first_missing == ~0ull;
  if (!cached) {
    u64 seek = hdd0 ? 13'000 : 10'000;
    if (g_hdd.last_path == path && first_missing >= g_hdd.last_end_offset && first_missing - g_hdd.last_end_offset < kReadAhead) {
      const u64 skipped = (first_missing - g_hdd.last_end_offset) * 1'000'000 / kRate;
      const u64 idle = start > g_hdd.last_end_time ? start - g_hdd.last_end_time : 0;
      seek = skipped > idle ? skipped - idle : 0;
    }
    duration += seek;
  }
  static const double scale = [] {  // ACVD_HDD_SCALE (T004): fraction of the console's read time to wait, default 1
    const char* e = std::getenv("ACVD_HDD_SCALE");
    double v = e ? std::atof(e) : 1.0;
    return v > 0 && v <= 1 ? v : 1.0;
  }();
  duration = u64(double(duration) * scale);
  const u64 end = std::max(g_hdd.busy_until, start) + duration;
  g_hdd.busy_until = end;
  if (!cached) {
    g_hdd.last_path = path;
    g_hdd.last_end_offset = offset + size;
    g_hdd.last_end_time = end;
  }
  return end;
}

s32 cellFsRead(u32 fd, u32 buf, u64 n, Ptr<be64> nread) {
  u64 done = 0, start = 0, offset = 0;
  std::string path;
  bool timed = false, hdd0 = false;
  if (hdd_timing_on()) {
    path = vfs::fd_path(fd);
    hdd0 = path.rfind("/dev_hdd0/", 0) == 0;
    timed = (hdd0 || path.rfind("/dev_hdd1/", 0) == 0) && vfs::lseek(fd, 0, 1 /* CELL_FS_SEEK_CUR */, &offset) == CELL_OK;
    start = lv2::system_time_us();
  }
  const u64 rd0 = lv2::system_time_us();
  s32 r = vfs::read(fd, ppu::mem() + buf, n, &done);
  if (const u64 rd = lv2::system_time_us() - rd0; rd > 30'000)
    LOG_I("fs", "slow cellFsRead: %llu of %llu bytes of '%s' took %.1f ms host time (thread '%s')", (unsigned long long)done,
          (unsigned long long)n, vfs::fd_path(fd).c_str(), double(rd) / 1000.0, cur_thread() ? cur_thread()->name.c_str() : "?");
  if (nread) *nread = done;
  if (timed && r == CELL_OK) {
    const u64 end = hdd_schedule_read(path, hdd0, done, start, offset);
    if (const u64 now = lv2::system_time_us(); end > now) {
      if (end - now > 50'000)
        LOG_I("fs", "HDD timing: read of %llu bytes at offset 0x%llx of '%s' waits %.1f ms (thread '%s')", (unsigned long long)done,
              (unsigned long long)offset, path.c_str(), double(end - now) / 1000.0, cur_thread() ? cur_thread()->name.c_str() : "?");
      lv2::sleep_us(end - now);
    }
  }
  return r;
}
s32 cellFsWrite(u32 fd, u32 buf, u64 n, Ptr<be64> nwrite) {
  u64 done = 0;
  s32 r = vfs::write(fd, ppu::mem() + buf, n, &done);
  if (nwrite) *nwrite = done;
  return r;
}
s32 cellFsClose(u32 fd) { return vfs::close(fd); }
s32 cellFsLseek(u32 fd, s64 off, u32 whence, Ptr<be64> pos) {
  u64 p = 0;
  s32 r = vfs::lseek(fd, off, s32(whence), &p);
  if (r == CELL_OK && pos) *pos = p;
  return r;
}
s32 cellFsFstat(u32 fd, Ptr<CellFsStat> sb) {
  vfs::Stat st;
  s32 r = vfs::fstat(fd, &st);
  if (r == CELL_OK) put_stat(sb, st, is_disc(vfs::fd_path(fd)));
  return r;
}
s32 cellFsStat(u32 path, Ptr<CellFsStat> sb) {
  std::string p = read_cstr(path);
  vfs::Stat st;
  s32 r = vfs::stat(p, &st);
  if (r == CELL_OK) put_stat(sb, st, is_disc(p));
  LOG_I("fs", "cellFsStat('%s') -> 0x%x", p.c_str(), u32(r));
  return r;
}
s32 cellFsOpendir(u32 path, Ptr<be32> fd) {
  std::string p = read_cstr(path);
  u32 f = 0;
  s32 r = vfs::opendir(p, &f);
  if (r == CELL_OK) *fd = f;
  LOG_D("fs", "cellFsOpendir('%s') -> 0x%x", p.c_str(), u32(r));
  return r;
}
s32 cellFsReaddir(u32 fd, Ptr<CellFsDirent> d, Ptr<be64> nread) {
  bool got = false;
  u8 type = 0;
  std::string name;
  s32 r = vfs::readdir(fd, &got, &type, &name);
  if (r != CELL_OK) return r;
  if (!got) {
    *nread = 0;
    return CELL_OK;
  }
  d->d_type = type;
  d->d_namlen = u8(std::min<size_t>(name.size(), 255));
  write_cstr(d.addr + 2, name, 256);
  *nread = sizeof(CellFsDirent);
  return CELL_OK;
}
s32 cellFsClosedir(u32 fd) { return vfs::closedir(fd); }
s32 cellFsMkdir(u32 path, s32 mode) { return vfs::mkdir(read_cstr(path)); }
s32 cellFsRmdir(u32 path) { return vfs::rmdir(read_cstr(path)); }
s32 cellFsUnlink(u32 path) { return vfs::unlink(read_cstr(path)); }
s32 cellFsRename(u32 from, u32 to) { return vfs::rename(read_cstr(from), read_cstr(to)); }
s32 cellFsFtruncate(u32 fd, u64 size) { return vfs::ftruncate(fd, size); }
s32 cellFsFGetBlockSize(u32 fd, Ptr<be64> sector, Ptr<be64> block) {
  vfs::Stat st;
  s32 r = vfs::fstat(fd, &st);
  if (r != CELL_OK) return r;
  u64 bs = is_disc(vfs::fd_path(fd)) ? 2048 : 4096;
  if (sector) *sector = bs;
  if (block) *block = bs;
  return CELL_OK;
}
// Stream reads (cellFsStRead*). The title imports only StRead/StReadStop/StReadFinish, not
// StReadInit/StReadStart, so no file can have a stream: every call reports the stream as not
// initialized (CELL_FS_ENXIO) for a valid descriptor, as the library does.
s32 stream_not_initialized(const char* fn, u32 fd) {
  vfs::Stat st;
  if (s32 r = vfs::fstat(fd, &st); r != CELL_OK) return r;
  static std::atomic<int> logged{0};
  if (logged++ < 4) LOG_W("fs", "%s(fd %u): no stream was initialized (CELL_FS_ENXIO)", fn, fd);
  return CELL_ENXIO;
}
s32 cellFsStRead(u32 fd, u32 buf, u64 size, u32 rsize) { return stream_not_initialized("cellFsStRead", fd); }
s32 cellFsStReadStop(u32 fd) { return stream_not_initialized("cellFsStReadStop", fd); }
s32 cellFsStReadFinish(u32 fd) { return stream_not_initialized("cellFsStReadFinish", fd); }
s32 cellFsFsync(u32 fd) { return CELL_OK; }
s32 cellFsGetFreeSize(u32 path, Ptr<be32> blockSize, Ptr<be64> freeBlocks) {
  if (blockSize) *blockSize = 4096;
  if (freeBlocks) *freeBlocks = (50ULL * 1024 * 1024 * 1024) / 4096;
  return CELL_OK;
}
s32 cellFsSdataOpen(u32 path, s32 flags, Ptr<be32> fd, u32 arg, u64 size) {
  if (!path || !fd) return CELL_EFAULT;
  std::string p = read_cstr(path);
  u32 f = 0;
  s32 r = sdata_open(p, flags, &f);
  if (r == CELL_OK) *fd = f;
  LOG_I("fs", "cellFsSdataOpen('%s', 0x%x) -> 0x%x fd %u", p.c_str(), flags, u32(r), f);
  return r;
}
// cellFsSdataOpenByFd (RPCS3 sys_fs_fcntl 0x80000009): the SDATA starts at `offset` inside the open
// file `mself_fd`; it is decrypted once into <prepared>/sdata/byfd/ and opened read-only.
s32 cellFsSdataOpenByFd(u32 mself_fd, s32 flags, Ptr<be32> sdata_fd, u64 offset, u32 arg, u64 size) {
  LOG_I("fs", "cellFsSdataOpenByFd(fd %u, flags 0%o, offset 0x%llx, arg 0x%x, size 0x%llx)", mself_fd, flags,
        (unsigned long long)offset, arg, (unsigned long long)size);
  if (!sdata_fd) return CELL_EFAULT;
  *sdata_fd = u32(-1);
  if (mself_fd < 3) return CELL_EBADF;
  if (flags) return CELL_EINVAL;
  u32 out = 0;
  s32 r = ::rt::sdata_open_by_fd(mself_fd, offset, &out);
  if (r == CELL_OK) *sdata_fd = out;
  return r;
}

// ---- LV2 syscalls ----
s32 sys_fs_open(u32 path, s32 flags, Ptr<be32> fd, s32 mode, u32 arg, u64 size) { return cellFsOpen(path, flags, fd, arg, size); }
s32 sys_fs_read(u32 fd, u32 buf, u64 n, Ptr<be64> nread) { return cellFsRead(fd, buf, n, nread); }
s32 sys_fs_write(u32 fd, u32 buf, u64 n, Ptr<be64> nwrite) { return cellFsWrite(fd, buf, n, nwrite); }
s32 sys_fs_close(u32 fd) { return cellFsClose(fd); }
s32 sys_fs_opendir(u32 path, Ptr<be32> fd) { return cellFsOpendir(path, fd); }
s32 sys_fs_readdir(u32 fd, Ptr<CellFsDirent> d, Ptr<be64> nread) { return cellFsReaddir(fd, d, nread); }
s32 sys_fs_closedir(u32 fd) { return cellFsClosedir(fd); }
s32 sys_fs_stat(u32 path, Ptr<CellFsStat> sb) { return cellFsStat(path, sb); }
s32 sys_fs_fstat(u32 fd, Ptr<CellFsStat> sb) { return cellFsFstat(fd, sb); }
s32 sys_fs_mkdir(u32 path, s32 mode) { return cellFsMkdir(path, mode); }
s32 sys_fs_rename(u32 from, u32 to) { return cellFsRename(from, to); }
s32 sys_fs_rmdir(u32 path) { return cellFsRmdir(path); }
s32 sys_fs_unlink(u32 path) { return cellFsUnlink(path); }
s32 sys_fs_lseek(u32 fd, s64 off, s32 whence, Ptr<be64> pos) { return cellFsLseek(fd, off, u32(whence), pos); }
s32 sys_fs_fsync(u32 fd) { return CELL_OK; }
s32 sys_fs_truncate(u32 path, u64 size) { return vfs::truncate(read_cstr(path), size); }
s32 sys_fs_ftruncate(u32 fd, u64 size) { return vfs::ftruncate(fd, size); }
s32 sys_fs_chmod(u32 path, s32 mode) {
  vfs::Stat st;
  return vfs::stat(read_cstr(path), &st);
}
s32 sys_fs_utime(u32 path, u32 timep) { return vfs::utime(read_cstr(path), 0, 0); }
s32 sys_fs_link(u32 from, u32 to) {
  LOG_W("fs", "sys_fs_link('%s','%s') not supported", read_cstr(from).c_str(), read_cstr(to).c_str());
  return CELL_ENOTSUP;
}

hle::SyscallTable s_fs({
    SYSCALL(801, sys_fs_open),
    SYSCALL(802, sys_fs_read),
    SYSCALL(803, sys_fs_write),
    SYSCALL(804, sys_fs_close),
    SYSCALL(805, sys_fs_opendir),
    SYSCALL(806, sys_fs_readdir),
    SYSCALL(807, sys_fs_closedir),
    SYSCALL(808, sys_fs_stat),
    SYSCALL(809, sys_fs_fstat),
    SYSCALL(810, sys_fs_link),
    SYSCALL(811, sys_fs_mkdir),
    SYSCALL(812, sys_fs_rename),
    SYSCALL(813, sys_fs_rmdir),
    SYSCALL(814, sys_fs_unlink),
    SYSCALL(815, sys_fs_utime),
    SYSCALL(818, sys_fs_lseek),
    SYSCALL(820, sys_fs_fsync),
    SYSCALL(831, sys_fs_truncate),
    SYSCALL(832, sys_fs_ftruncate),
    SYSCALL(834, sys_fs_chmod),
});


}  // namespace

// Decrypts the SDATA view at `offset` inside open file `fd` (used by cellFsSdataOpenByFd and the
// control `sdatfd` test aid).
s32 sdata_open_by_fd(u32 fd, u64 offset, u32* out_fd) {
  constexpr s32 CELL_EFSSPECIFIC = s32(0x80010038);
  vfs::Stat st;
  if (vfs::fstat(fd, &st) != CELL_OK || st.is_dir) return CELL_EBADF;
  std::string gp = vfs::fd_path(fd);
  if (offset >= st.size) {
    LOG_W("fs", "SdataOpenByFd(%s @0x%llx): offset beyond the file end (0x%llx)", gp.c_str(), (unsigned long long)offset,
          (unsigned long long)st.size);
    return CELL_EFSSPECIFIC;
  }
  std::vector<u8> in(size_t(st.size - offset));
  u64 got = 0;
  if (vfs::pread(fd, offset, in.data(), in.size(), &got) != CELL_OK || got != in.size()) return CELL_EFSSPECIFIC;
  if (!sdata::is_sdata(in.data(), in.size())) {
    LOG_W("fs", "SdataOpenByFd(%s @0x%llx): no SDATA header there", gp.c_str(), (unsigned long long)offset);
    return CELL_EFSSPECIFIC;
  }
  namespace fs = std::filesystem;
  fs::path dir = fs::path(cfg().prepared) / "sdata" / "byfd";
  char offs[40];
  std::snprintf(offs, sizeof offs, "@%llx", (unsigned long long)offset);
  fs::path dec = dir / (fs::path(gp).filename().string() + offs + "." + path_hash(gp) + "." + std::to_string(in.size()) + ".dec");
  {
    std::lock_guard lk(g_sdata_mu);
    std::error_code ec;
    if (!fs::exists(dec, ec)) {
      std::vector<u8> plain;
      std::string err;
      if (!sdata::decrypt(in, plain, err)) {
        LOG_E("fs", "SdataOpenByFd(%s @0x%llx): decryption failed: %s", gp.c_str(), (unsigned long long)offset, err.c_str());
        return CELL_EFSSPECIFIC;
      }
      fs::create_directories(dir, ec);
      fs::path tmp = dec;
      tmp += ".tmp";
      {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char*>(plain.data()), std::streamsize(plain.size()));
        if (!o) return CELL_EFSSPECIFIC;
      }
      fs::rename(tmp, dec, ec);
      if (ec) return CELL_EFSSPECIFIC;
      LOG_I("fs", "SdataOpenByFd(%s @0x%llx): decrypted %zu -> %zu bytes into %s", gp.c_str(), (unsigned long long)offset,
            in.size(), plain.size(), dec.string().c_str());
    }
  }
  u32 out = 0;
  s32 r = vfs::open_host(gp, dec, &out);
  if (r == CELL_OK && out_fd) *out_fd = out;
  return r;
}


static hle::Module s_module("sys_fs", {
    HLE_FN(cellFsAioFinish),
    HLE_FN(cellFsAioInit),
    HLE_FN(cellFsAioRead),
    HLE_FN(cellFsAioWrite),
    HLE_FN(cellFsClose),
    HLE_FN(cellFsClosedir),
    HLE_FN(cellFsFGetBlockSize),
    HLE_FN(cellFsFstat),
    HLE_FN(cellFsFsync),
    HLE_FN(cellFsFtruncate),
    HLE_FN(cellFsGetFreeSize),
    HLE_FN(cellFsLseek),
    HLE_FN(cellFsMkdir),
    HLE_FN(cellFsOpen),
    HLE_FN(cellFsOpendir),
    HLE_FN(cellFsRead),
    HLE_FN(cellFsReaddir),
    HLE_FN(cellFsRename),
    HLE_FN(cellFsRmdir),
    HLE_FN(cellFsSdataOpen),
    HLE_FN(cellFsSdataOpenByFd),
    HLE_FN(cellFsStat),
    HLE_FN(cellFsStRead),
    HLE_FN(cellFsStReadFinish),
    HLE_FN(cellFsStReadStop),
    HLE_FN(cellFsUnlink),
    HLE_FN(cellFsWrite),
});

}  // namespace rt
