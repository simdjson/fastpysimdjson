// Compressed input: gzip (libdeflate) and zstd (the zstd decoder), included
// by fastsimdjson.cpp after Python.h.
//
// A function that reads JSON recognizes compressed input by its first bytes
// (no JSON text starts with them) and decompresses it into a bytes object
// that it then reads in place of its input.
//
// zstd data made of several frames that each record their decompressed size
// (as `zstd` writes from a file, or a writer that starts a new frame every
// few hundred KiB) is decompressed on several threads: each frame goes to
// its place in the output. Other zstd data, and gzip, are decompressed on
// one thread.
#pragma once

#include "libdeflate.h"
#include "zstd.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <system_error>
#include <thread>
#include <vector>

namespace compressed {

enum class codec { none, gzip, zstd };

inline uint32_t read_le32(const unsigned char *p) {
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

// The format of the n bytes at data, from their first bytes. JSON text cannot
// start with any of these: 0x1F is a control character, and a zstd frame
// starts with 0x28 0xB5 ('(' then a UTF-8 continuation byte), a skippable
// frame with one of 'P' to '_' then '*'.
inline codec detect(const char *data, size_t n) {
  const auto *p = reinterpret_cast<const unsigned char *>(data);
  if (n >= 2 && p[0] == 0x1F && p[1] == 0x8B) {
    return codec::gzip;
  }
  if (n >= 4) {
    uint32_t magic = read_le32(p);
    if (magic == ZSTD_MAGICNUMBER ||
        (magic & ZSTD_MAGIC_SKIPPABLE_MASK) == ZSTD_MAGIC_SKIPPABLE_START) {
      return codec::zstd;
    }
  }
  return codec::none;
}

// Thread-local reusable decompressor contexts and scratch buffer. Pure C/C++
// resources (no Python objects), so safe to free in thread-local destruction
// and in fastsimdjson.release().
struct ThreadCache {
  libdeflate_decompressor *deflate = nullptr;
  ZSTD_DCtx *zstd = nullptr;
  char *scratch = nullptr;
  size_t scratch_cap = 0; // total allocated bytes (including any padding)
  static constexpr size_t SCRATCH_MAX = size_t(4) << 20;

  libdeflate_decompressor *get_deflate() {
    if (deflate == nullptr) {
      deflate = libdeflate_alloc_decompressor();
    }
    return deflate;
  }
  ZSTD_DCtx *get_zstd() {
    if (zstd == nullptr) {
      zstd = ZSTD_createDCtx();
    }
    return zstd;
  }
  void release() {
    if (deflate != nullptr) {
      libdeflate_free_decompressor(deflate);
      deflate = nullptr;
    }
    if (zstd != nullptr) {
      ZSTD_freeDCtx(zstd);
      zstd = nullptr;
    }
    free(scratch);
    scratch = nullptr;
    scratch_cap = 0;
  }
  ~ThreadCache() { release(); }
};
inline thread_local ThreadCache g_cache;

// A malloc'd scratch buffer filled without ever re-acquiring the GIL, with
// `padding` extra bytes at the end (for simdjson). Takes and returns the
// thread's cached scratch buffer so nested calls stay isolated.
struct RawOutput {
  char *buf = nullptr;
  size_t capacity = 0; // usable bytes (excluding padding)
  size_t size = 0;
  size_t max_size = SIZE_MAX;
  size_t padding = 0;
  const char *error = nullptr;

  explicit RawOutput(size_t pad = 0) : padding(pad) {
    if (g_cache.scratch != nullptr && g_cache.scratch_cap > padding) {
      buf = g_cache.scratch;
      capacity = g_cache.scratch_cap - padding;
      g_cache.scratch = nullptr;
      g_cache.scratch_cap = 0;
    }
  }
  RawOutput(const RawOutput &) = delete;
  RawOutput &operator=(const RawOutput &) = delete;
  ~RawOutput() {
    if (buf != nullptr) {
      size_t total = capacity + padding;
      if (total <= ThreadCache::SCRATCH_MAX && total > g_cache.scratch_cap) {
        free(g_cache.scratch);
        g_cache.scratch = buf;
        g_cache.scratch_cap = total;
      } else {
        free(buf);
      }
    }
  }
  char *data() { return buf; }

  bool reserve(size_t want) {
    if (buf != nullptr && want <= capacity) {
      return true;
    }
    if (want > max_size) {
      error = "too_large";
      return false;
    }
    if (want > SIZE_MAX - padding) {
      error = "memory";
      return false;
    }
    size_t alloc = std::max<size_t>(want + padding, 1);
    char *p = static_cast<char *>(realloc(buf, alloc));
    if (p == nullptr) {
      error = "memory";
      return false;
    }
    buf = p;
    capacity = alloc - padding;
    return true;
  }

  bool grow(size_t want) {
    size_t doubled = capacity > SIZE_MAX / 2 ? SIZE_MAX : capacity * 2;
    size_t target = std::max(want, doubled);
    if (target > max_size) {
      target = std::max(want, max_size);
    }
    return reserve(target);
  }
};

// A bytes object being filled without the GIL. It is allocated, and grown,
// with the GIL, which it takes back for that (the caller detached with
// PyEval_SaveThread and gives its thread state).
struct Output {
  PyObject *bytes = nullptr;
  size_t capacity = 0;
  size_t size = 0;
  size_t max_size = SIZE_MAX;
  PyThreadState **saved = nullptr; // the caller's thread state, while detached
  const char *error = nullptr;     // set when a call fails, with the GIL released

  ~Output() {
    // Only with the GIL: Output lives in a function that holds it.
    Py_XDECREF(bytes);
  }
  char *data() { return PyBytes_AS_STRING(bytes); }

  // Room for at least `want` bytes in all. Without the GIL.
  bool reserve(size_t want) {
    if (want <= capacity) {
      return true;
    }
    if (want > max_size) {
      error = "too_large";
      return false;
    }
    if (size_t(want) > size_t(PY_SSIZE_T_MAX)) {
      error = "memory";
      return false;
    }
    PyEval_RestoreThread(*saved);
    bool ok;
    if (bytes == nullptr) {
      bytes = PyBytes_FromStringAndSize(nullptr, Py_ssize_t(want));
      ok = bytes != nullptr;
    } else {
      ok = _PyBytes_Resize(&bytes, Py_ssize_t(want)) == 0; // frees bytes on failure
    }
    if (!ok) {
      PyErr_Clear();
      error = "memory";
    } else {
      capacity = want;
    }
    *saved = PyEval_SaveThread();
    return ok;
  }

  // Twice the capacity, at least `want`, at most max_size.
  bool grow(size_t want) {
    size_t doubled = capacity > SIZE_MAX / 2 ? SIZE_MAX : capacity * 2;
    size_t target = std::max(want, doubled);
    if (target > max_size) {
      target = std::max(want, max_size);
    }
    return reserve(target);
  }
};

// gzip: every member, one after the other (as `gzip -d`, which accepts
// concatenated files and the output of pigz). Without the GIL.
template <class Out> inline void gunzip(const char *in, size_t n, Out &out) {
  libdeflate_decompressor *d = g_cache.get_deflate();
  if (d == nullptr) {
    out.error = "memory";
    return;
  }
  // The last member records the size of its output modulo 2^32: the size of
  // the whole output for a file of one member under 4 GiB.
  size_t guess = n >= 18 ? read_le32(reinterpret_cast<const unsigned char *>(in) + n - 4) : 0;
  size_t init = std::min(std::max<size_t>(guess, 64), out.max_size);
  if (init > 0 && !out.reserve(init)) {
    return;
  }
  size_t pos = 0;
  char dummy = 0;
  while (pos < n) {
    size_t used_in = 0, used_out = 0;
    size_t avail = out.capacity - out.size;
    char *dst = avail > 0 ? out.data() + out.size : &dummy;
    libdeflate_result r = libdeflate_gzip_decompress_ex(
        d, in + pos, n - pos, dst, avail, &used_in, &used_out);
    if (r == LIBDEFLATE_SUCCESS) {
      pos += used_in;
      out.size += used_out;
      continue;
    }
    if (r == LIBDEFLATE_INSUFFICIENT_SPACE) {
      // The member is decompressed again into a buffer at least twice as
      // large, or eight times its compressed input, whichever is more.
      size_t rest = n - pos;
      size_t want = out.size + (rest > SIZE_MAX / 8 ? SIZE_MAX / 8 : rest * 8);
      if (out.capacity == out.max_size) {
        out.error = "too_large";
        break;
      }
      if (!out.grow(want)) {
        break;
      }
      continue;
    }
    out.error = "invalid gzip data";
    break;
  }
}

struct Frame {
  size_t offset;      // in the input
  size_t csize;       // compressed size
  size_t at;          // offset in the output
  size_t dsize;       // decompressed size (once known)
  bool known;         // the frame records its decompressed size
  std::vector<char> data; // the output of a frame without its size, until copied
};

// What each thread of parallel_frames has: a zstd context, and a buffer
// (from malloc) that it may grow.
struct Worker {
  ZSTD_DCtx *ctx = nullptr;
  char *buf = nullptr;
  size_t capacity = 0;
  Worker() = default;
  Worker(const Worker &) = delete;
  Worker &operator=(const Worker &) = delete;
  ~Worker() {
    ZSTD_freeDCtx(ctx);
    free(buf);
  }
  // Room for at least `want` bytes in buf (the bytes in it are kept).
  bool reserve(size_t want) {
    if (want <= capacity) {
      return true;
    }
    size_t c = std::max(want, capacity > SIZE_MAX / 2 ? SIZE_MAX : capacity * 2);
    char *p = static_cast<char *>(realloc(buf, c));
    if (p == nullptr) {
      return false;
    }
    buf = p;
    capacity = c;
    return true;
  }
};

// Calls work(worker, i) for i in [0, count) on up to `threads` threads, each
// with a Worker of its own, until a call returns false. Returns false if a
// call did, or if a thread could not get its Worker. Without the GIL.
template <class F> bool parallel_frames(size_t count, size_t threads, F &&work) {
  std::atomic<size_t> next{0};
  std::atomic<bool> failed{false};
  auto run = [&]() {
    try {
      Worker w;
      w.ctx = ZSTD_createDCtx();
      if (w.ctx == nullptr) {
        failed.store(true);
        return;
      }
      for (;;) {
        size_t i = next.fetch_add(1);
        if (i >= count || failed.load(std::memory_order_relaxed)) {
          break;
        }
        if (!work(w, i)) {
          failed.store(true);
        }
      }
    } catch (...) { // std::bad_alloc, from work()
      failed.store(true);
    }
  };
  std::vector<std::thread> helpers;
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
  size_t n = std::min(threads, count);
  for (size_t t = 1; t < n; t++) {
    try {
      helpers.emplace_back(run);
    } catch (...) { // std::system_error (no more threads), std::bad_alloc
      break;
    }
  }
#else
  (void)threads;
#endif
  run();
  for (std::thread &h : helpers) {
    h.join();
  }
  return !failed.load();
}

// Decompresses one frame of unknown size into f.data. Without the GIL.
inline bool unzstd_unknown(ZSTD_DCtx *ctx, const char *in, Frame &f, size_t max_size,
                           const char **error) {
  try {
    ZSTD_DCtx_reset(ctx, ZSTD_reset_session_only);
    ZSTD_inBuffer input{in + f.offset, f.csize, 0};
    f.data.resize(std::max<size_t>(f.csize * 8, 1 << 16));
    size_t size = 0;
    for (;;) {
      if (size == f.data.size()) {
        if (size >= max_size) {
          *error = "too_large";
          return false;
        }
        f.data.resize(std::min(size * 2, std::max(max_size, size + 1)));
      }
      ZSTD_outBuffer output{f.data.data(), f.data.size(), size};
      size_t r = ZSTD_decompressStream(ctx, &output, &input);
      size = output.pos;
      if (ZSTD_isError(r)) {
        *error = "invalid zstd data";
        return false;
      }
      if (r == 0) { // the end of the frame
        break;
      }
      if (input.pos == input.size && output.pos < output.size) {
        *error = "truncated zstd data";
        return false;
      }
    }
    f.dsize = size;
    return true;
  } catch (const std::bad_alloc &) {
    *error = "memory";
    return false;
  }
}

// The frames of the zstd data in[0, n), found from their headers and those
// of their blocks, without decompressing them. *unknown counts the frames
// without their size, *total adds the sizes of the others. Returns null, or
// an error ("invalid zstd data", "too_large", "memory").
inline const char *scan_zstd(const char *in, size_t n, std::vector<Frame> &frames,
                             size_t *unknown, size_t *total) {
  *unknown = 0;
  *total = 0;
  try {
    for (size_t pos = 0; pos < n;) {
      size_t c = ZSTD_findFrameCompressedSize(in + pos, n - pos);
      if (ZSTD_isError(c) || c == 0) {
        return "invalid zstd data";
      }
      uint32_t magic = read_le32(reinterpret_cast<const unsigned char *>(in) + pos);
      size_t dsize = 0;
      bool known = true;
      if ((magic & ZSTD_MAGIC_SKIPPABLE_MASK) != ZSTD_MAGIC_SKIPPABLE_START) {
        unsigned long long s = ZSTD_getFrameContentSize(in + pos, c);
        if (s == ZSTD_CONTENTSIZE_ERROR) {
          return "invalid zstd data";
        }
        if (s == ZSTD_CONTENTSIZE_UNKNOWN) {
          known = false;
          (*unknown)++;
        } else if (s > SIZE_MAX - *total) {
          return "too_large";
        } else {
          dsize = size_t(s);
          *total += dsize;
        }
      }
      frames.push_back(Frame{pos, c, 0, dsize, known, {}});
      pos += c;
    }
  } catch (const std::bad_alloc &) {
    return "memory";
  }
  return nullptr;
}

// zstd: every frame, skippable frames ignored (as `zstd -d`). Without the
// GIL.
template <class Out> inline void unzstd(const char *in, size_t n, Out &out, size_t threads) {
  // Fast path: a single frame with known decompressed size (the usual case).
  // Reuses this thread's ZSTD_DCtx and avoids Frame vector / thread setup.
  if (n >= 4) {
    size_t first_c = ZSTD_findFrameCompressedSize(in, n);
    if (!ZSTD_isError(first_c) && first_c == n) {
      uint32_t magic = read_le32(reinterpret_cast<const unsigned char *>(in));
      if ((magic & ZSTD_MAGIC_SKIPPABLE_MASK) == ZSTD_MAGIC_SKIPPABLE_START) {
        out.size = 0;
        return;
      }
      unsigned long long s = ZSTD_getFrameContentSize(in, n);
      if (s != ZSTD_CONTENTSIZE_ERROR && s != ZSTD_CONTENTSIZE_UNKNOWN) {
        if (s > out.max_size) {
          out.error = "too_large";
          return;
        }
        size_t dsize = size_t(s);
        if (dsize > 0 && !out.reserve(dsize)) {
          return;
        }
        ZSTD_DCtx *ctx = g_cache.get_zstd();
        if (ctx == nullptr) {
          out.error = "memory";
          return;
        }
        size_t r = ZSTD_decompressDCtx(ctx, dsize ? out.data() : nullptr, dsize, in, n);
        if (ZSTD_isError(r) || r != dsize) {
          out.error = "invalid zstd data";
          return;
        }
        out.size = dsize;
        return;
      }
    }
  }
  std::vector<Frame> frames;
  size_t unknown; // frames without their size
  size_t total;   // the decompressed size of the frames with their size
  if (const char *e = scan_zstd(in, n, frames, &unknown, &total)) {
    out.error = e;
    return;
  }
  if (total > out.max_size) {
    out.error = "too_large";
    return;
  }
  if (unknown != 0 && (threads <= 1 || frames.size() == 1)) {
    // One thread, or a single frame (written as a stream): decompress the
    // whole input as a stream, straight into the output.
    ZSTD_DCtx *ctx = g_cache.get_zstd();
    if (ctx == nullptr) {
      out.error = "memory";
      return;
    }
    ZSTD_DCtx_reset(ctx, ZSTD_reset_session_only);
    size_t start = n > SIZE_MAX / 8 ? SIZE_MAX : std::max<size_t>(n * 8, 1 << 16);
    if (out.reserve(std::max(total, std::min(start, out.max_size)))) {
      ZSTD_inBuffer input{in, n, 0};
      for (;;) {
        if (out.size == out.capacity) {
          if (out.capacity >= out.max_size) {
            out.error = "too_large";
            break;
          }
          if (!out.grow(out.capacity + 1)) {
            break;
          }
        }
        ZSTD_outBuffer output{out.data(), out.capacity, out.size};
        size_t last = ZSTD_decompressStream(ctx, &output, &input);
        out.size = output.pos;
        if (ZSTD_isError(last)) {
          out.error = "invalid zstd data";
          break;
        }
        if (input.pos == input.size && output.pos < output.size) {
          if (last != 0) {
            out.error = "truncated zstd data";
          }
          break;
        }
      }
    }
    return;
  }
  if (unknown != 0) {
    // The frames without their size first, each into a buffer of its own
    // (to be copied into place below).
    std::vector<size_t> pending;
    try {
      pending.reserve(unknown);
    } catch (const std::bad_alloc &) {
      out.error = "memory";
      return;
    }
    for (size_t i = 0; i < frames.size(); i++) {
      if (!frames[i].known) {
        pending.push_back(i);
      }
    }
    std::atomic<const char *> error{nullptr};
    bool ok = parallel_frames(pending.size(), threads, [&](Worker &w, size_t k) {
      const char *e = nullptr;
      if (unzstd_unknown(w.ctx, in, frames[pending[k]], out.max_size, &e)) {
        return true;
      }
      const char *expected = nullptr;
      error.compare_exchange_strong(expected, e);
      return false;
    });
    if (!ok) {
      out.error = error.load() != nullptr ? error.load() : "memory";
      return;
    }
    for (size_t i : pending) {
      if (frames[i].dsize > out.max_size - total) {
        out.error = "too_large";
        return;
      }
      total += frames[i].dsize;
    }
  }
  size_t at = 0;
  for (Frame &f : frames) {
    f.at = at;
    at += f.dsize;
  }
  // Each frame to its place in the output, on several threads if there is
  // enough to do (a thread for each MiB at most).
  if (!out.reserve(std::max<size_t>(total, 1))) {
    return;
  }
  char *dst = out.data();
  size_t t = std::max<size_t>(1, std::min(threads, total >> 20));
  bool ok = parallel_frames(frames.size(), t, [&](Worker &w, size_t i) {
    Frame &f = frames[i];
    if (!f.known) {
      if (f.dsize != 0) {
        memcpy(dst + f.at, f.data.data(), f.dsize);
      }
      std::vector<char>().swap(f.data);
      return true;
    }
    // A skippable frame, or one of size 0, is still checked.
    size_t r = ZSTD_decompressDCtx(w.ctx, f.dsize ? dst + f.at : nullptr, f.dsize,
                                   in + f.offset, f.csize);
    return !ZSTD_isError(r) && r == f.dsize;
  });
  if (!ok) {
    out.error = "invalid zstd data";
    return;
  }
  out.size = total;
}

// ---------------------------------------------------------------------------
// Single pass: instead of decompressing all the frames and then reading the
// whole output, each thread takes a block of whole frames, decompresses it
// into a buffer of its own and reads it at once, while it is in the cache.
// ---------------------------------------------------------------------------

// The frames of zstd data, grouped into blocks of consecutive frames: block
// b holds the frames [starts[b], starts[b + 1]).
struct Blocks {
  std::vector<Frame> frames;
  std::vector<size_t> starts;
  size_t count() const { return starts.empty() ? 0 : starts.size() - 1; }
};

// Groups the frames of the zstd data in[0, n) into blocks of about `target`
// bytes of output (four times its compressed size for a frame without its
// size). Returns false if the data is not valid zstd.
inline bool plan_blocks(const char *in, size_t n, size_t target, Blocks &blocks) {
  size_t unknown, total;
  if (scan_zstd(in, n, blocks.frames, &unknown, &total) != nullptr) {
    return false;
  }
  try {
    blocks.starts.push_back(0);
    size_t size = 0;
    for (size_t i = 0; i < blocks.frames.size(); i++) {
      const Frame &f = blocks.frames[i];
      size += f.known ? f.dsize : (f.csize > SIZE_MAX / 4 ? SIZE_MAX / 4 : f.csize * 4);
      if (size >= target) {
        blocks.starts.push_back(i + 1);
        size = 0;
      }
    }
    if (blocks.starts.back() != blocks.frames.size()) {
      blocks.starts.push_back(blocks.frames.size());
    }
  } catch (const std::bad_alloc &) {
    return false;
  }
  return true;
}

// Decompresses the frames of block b into w.buf, followed by `padding` bytes
// of room; *size gets the size of the output. Without the GIL.
inline bool decompress_block(Worker &w, const char *in, const Blocks &blocks, size_t b,
                             size_t padding, size_t *size) {
  size_t pos = 0;
  for (size_t i = blocks.starts[b]; i < blocks.starts[b + 1]; i++) {
    const Frame &f = blocks.frames[i];
    if (f.known) {
      if (!w.reserve(pos + f.dsize + padding)) {
        return false;
      }
      // A skippable frame, or one of size 0, is still checked.
      size_t r = ZSTD_decompressDCtx(w.ctx, w.buf + pos, f.dsize, in + f.offset, f.csize);
      if (ZSTD_isError(r) || r != f.dsize) {
        return false;
      }
      pos += f.dsize;
      continue;
    }
    ZSTD_DCtx_reset(w.ctx, ZSTD_reset_session_only);
    ZSTD_inBuffer input{in + f.offset, f.csize, 0};
    if (!w.reserve(pos + std::max<size_t>(f.csize * 4, 1 << 16) + padding)) {
      return false;
    }
    for (;;) {
      if (pos + padding >= w.capacity && !w.reserve(w.capacity + 1)) {
        return false;
      }
      ZSTD_outBuffer output{w.buf, w.capacity - padding, pos};
      size_t r = ZSTD_decompressStream(w.ctx, &output, &input);
      pos = output.pos;
      if (ZSTD_isError(r)) {
        return false;
      }
      if (r == 0) { // the end of the frame
        break;
      }
      if (input.pos == input.size && output.pos < output.size) {
        return false; // truncated
      }
    }
  }
  *size = pos;
  return true;
}

// The blocks of zstd frames, decompressed as they are asked for by the
// threads of simdjson_arrow or simdjson_msgpack (the get function of their
// ndjson_blocks): each worker has a zstd context and a buffer of its own,
// reused from block to block. Every block but the last must end with a line
// feed, so that no NDJSON record spans two blocks (and no number is cut in
// two). Without the GIL.
struct BlockSource {
  const char *in;
  const Blocks &blocks;
  std::vector<std::unique_ptr<Worker>> workers;

  // Up to `threads` workers. Throws std::bad_alloc.
  BlockSource(const char *in, const Blocks &blocks, size_t threads)
      : in(in), blocks(blocks), workers(std::max<size_t>(std::min(threads, blocks.count()), 1)) {}

  // Decompresses block b for worker w into *data (followed by `padding`
  // bytes of room) and *size; returns null, or an error message.
  const char *get(size_t w, size_t b, size_t padding, const char **data, size_t *size) {
    if (w >= workers.size()) {
      return "no such worker";
    }
    if (!workers[w]) {
      auto worker = std::make_unique<Worker>();
      worker->ctx = ZSTD_createDCtx();
      if (worker->ctx == nullptr) {
        return "out of memory";
      }
      workers[w] = std::move(worker);
    }
    Worker &me = *workers[w];
    if (!decompress_block(me, in, blocks, b, padding, size)) {
      return "invalid zstd data";
    }
    if (b + 1 != blocks.count() && *size != 0 && me.buf[*size - 1] != '\n') {
      return "a block does not end with a line feed";
    }
    *data = me.buf; // a block has a frame: decompress_block reserved the padding
    return nullptr;
  }

  // The bytes of output of all the blocks, as plan_blocks estimates them.
  size_t size_hint() const {
    size_t total = 0;
    for (const Frame &f : blocks.frames) {
      size_t add = f.known ? f.dsize : (f.csize > SIZE_MAX / 4 ? SIZE_MAX / 4 : f.csize * 4);
      total = add > SIZE_MAX - total ? SIZE_MAX : total + add;
    }
    return total;
  }
};

} // namespace compressed

// Decompresses in[0, n) into a RawOutput scratch buffer (never allocates a
// PyBytesObject or re-acquires the GIL during decompression). Returns false
// with a Python exception set on error.
inline bool decompress_to_raw(const char *in, size_t n, compressed::codec c, size_t threads,
                              size_t max_size, compressed::RawOutput &out) {
  out.max_size = max_size;
  Py_BEGIN_ALLOW_THREADS
  if (c == compressed::codec::gzip) {
    compressed::gunzip(in, n, out);
  } else {
    compressed::unzstd(in, n, out, threads);
  }
  Py_END_ALLOW_THREADS
  if (out.error != nullptr) {
    if (strcmp(out.error, "memory") == 0) {
      PyErr_NoMemory();
      return false;
    }
    if (strcmp(out.error, "too_large") == 0) {
      PyErr_Format(PyExc_ValueError, "decompressed data larger than max_size (%zu bytes)",
                   max_size);
      return false;
    }
    PyErr_SetString(PyExc_ValueError, out.error);
    return false;
  }
  if (out.buf == nullptr && !out.reserve(0)) {
    PyErr_NoMemory();
    return false;
  }
  return true;
}

// The decompressed bytes of the n bytes at in (gzip or zstd, as detected),
// as a new bytes object, or nullptr with ValueError (MemoryError). Releases
// the GIL while it decompresses.
inline PyObject *decompress_buffer(const char *in, size_t n, compressed::codec c, size_t threads,
                                   size_t max_size) {
  compressed::Output out;
  out.max_size = max_size;
  PyThreadState *saved = PyEval_SaveThread();
  out.saved = &saved;
  if (c == compressed::codec::gzip) {
    compressed::gunzip(in, n, out);
  } else {
    compressed::unzstd(in, n, out, threads);
  }
  PyEval_RestoreThread(saved);
  if (out.error != nullptr) {
    if (strcmp(out.error, "memory") == 0) {
      return PyErr_NoMemory();
    }
    if (strcmp(out.error, "too_large") == 0) {
      PyErr_Format(PyExc_ValueError, "decompressed data larger than max_size (%zu bytes)",
                   max_size);
      return nullptr;
    }
    PyErr_SetString(PyExc_ValueError, out.error);
    return nullptr;
  }
  if (out.bytes == nullptr) { // nothing was reserved
    return PyBytes_FromStringAndSize(nullptr, 0);
  }
  if (out.size != out.capacity && _PyBytes_Resize(&out.bytes, Py_ssize_t(out.size)) != 0) {
    out.bytes = nullptr; // freed by _PyBytes_Resize
    return nullptr;
  }
  PyObject *r = out.bytes;
  out.bytes = nullptr;
  return r;
}
