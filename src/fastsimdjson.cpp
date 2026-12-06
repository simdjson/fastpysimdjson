// Fast Python binding for simdjson: parse JSON into native Python objects.
#define PY_SSIZE_T_CLEAN
#include <Python.h>

// Pyodide's pyconfig.h defines _REENTRANT, which enables threads in simdjson:
// parse_many would then start a thread, which fails without pthreads, in a
// noexcept function (a crash).
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
#undef _REENTRANT
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

// simdjson.cpp is compiled here (a unity build) so that dumps can call its
// float-to-decimal routine, dtoa_impl::dragonbox, directly.
#include "simdjson.h"
#include "simdjson.cpp"
#include "simdjson_arrow.h" // NDJSON to Arrow and back (vendor/simdjson_arrow.cpp)
#include "simdjson_msgpack.h" // JSON to MessagePack and back (vendor/simdjson_msgpack.cpp)
#include "simdutf.h"
#include "zmij.h" // shortest float digits for dumps and dumpb (in vendor/simdjson_arrow.cpp)
#include "compressed.h" // gzip and zstd input (vendor/libdeflate, vendor/zstddeclib.c)

#ifdef _MSC_VER
#include <intrin.h>
inline int ctz64(uint64_t x) {
  unsigned long i;
  _BitScanForward64(&i, x);
  return int(i);
}
inline int clz64(uint64_t x) {
  unsigned long i;
  _BitScanReverse64(&i, x);
  return 63 - int(i);
}
#else
inline int ctz64(uint64_t x) { return __builtin_ctzll(x); }
inline int clz64(uint64_t x) { return __builtin_clzll(x); }
#endif

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <immintrin.h>
#endif
#define FSJ_SSE2 1
#elif defined(__ARM_NEON) || defined(_M_ARM64)
#include <arm_neon.h>
#define FSJ_NEON 1
#endif

#if defined(_MSC_VER) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define FSJ_LITTLE_ENDIAN 1
#endif

#if PY_VERSION_HEX >= 0x030D0000
// No longer declared in the public headers since 3.13, but still exported.
extern "C" int _PyDict_SetItem_KnownHash(PyObject *mp, PyObject *key,
                                         PyObject *item, Py_hash_t hash);
#endif
#if defined(Py_GIL_DISABLED) && PY_VERSION_HEX >= 0x030E0000
extern "C" void _Py_SetImmortal(PyObject *op); // exported, not declared
#endif

#if defined(Py_GIL_DISABLED) && PY_VERSION_HEX >= 0x030D0000
// Without the GIL, _PyDict_SetItem_KnownHash locks the dict for each item.
// The dicts that loads builds are new and seen by no other thread until
// they are returned: they are filled without the lock.
extern "C" int _PyDict_SetItem_KnownHash_LockHeld(PyDictObject *mp, PyObject *key,
                                                  PyObject *item, Py_hash_t hash);
inline int new_dict_set_item(PyObject *mp, PyObject *key, PyObject *item, Py_hash_t hash) {
  return _PyDict_SetItem_KnownHash_LockHeld(reinterpret_cast<PyDictObject *>(mp), key, item, hash);
}
#else
inline int new_dict_set_item(PyObject *mp, PyObject *key, PyObject *item, Py_hash_t hash) {
  return _PyDict_SetItem_KnownHash(mp, key, item, hash);
}
#endif

#ifdef _MSC_VER
#define FSJ_ALWAYS_INLINE __forceinline
#define FSJ_NOINLINE __declspec(noinline)
#define FSJ_UNLIKELY(x) (x)
#else
#define FSJ_ALWAYS_INLINE __attribute__((always_inline)) inline
#define FSJ_NOINLINE __attribute__((noinline))
#define FSJ_UNLIKELY(x) __builtin_expect(!!(x), 0)
#endif

namespace {

using simdjson::dom::document;
using simdjson::dom::parser;

PyObject *JSONDecodeError = nullptr;
PyObject *json_JSONDecodeError = nullptr;
PyObject *json_loads = nullptr;
// json.loads with the first value of a repeated key (see _first_keys).
PyObject *json_first_loads = nullptr;
size_t g_page_size = 4096;

// ---------------------------------------------------------------------------
// Key cache: direct-mapped cache of short ASCII keys. Keys in JSON documents
// repeat a lot; reusing the same str object (with its cached hash) avoids an
// allocation and a hash computation per key. The cache is per thread: a
// process-global cache would race once the GIL is off.
// ---------------------------------------------------------------------------
constexpr size_t KEY_CACHE_SIZE = 2048; // power of two
constexpr size_t KEY_CACHE_MAX_LEN = 64;

// For keys of up to 16 bytes, (len, head, tail) identifies the key exactly;
// longer keys also compare the middle bytes.
struct KeyCacheEntry {
  PyObject *key = nullptr;
  uint64_t len = 0;
  uint64_t head = 0; // first 8 bytes (zero-padded)
  uint64_t tail = 0; // last 8 bytes (0 if len <= 8)
};

void clear_cache(KeyCacheEntry *cache) {
  for (size_t i = 0; i < KEY_CACHE_SIZE; i++) {
    Py_XDECREF(cache[i].key);
    cache[i] = KeyCacheEntry{};
  }
}

// True when this thread may DECREF. A thread-local destructor can run after
// the thread state is gone, or during interpreter finalization; leaking the
// cached strings is safer than touching them then.
bool caches_can_decref() {
#if PY_VERSION_HEX >= 0x030D0000
  return Py_IsInitialized() && !Py_IsFinalizing() &&
         PyThreadState_GetUnchecked() != nullptr;
#else
  return Py_IsInitialized() && PyGILState_GetThisThreadState() != nullptr;
#endif
}

// One simdjson parser per thread, plus that thread's key and string caches.
// The parser is large once a document has been parsed, so it is a pointer
// and release() can delete it. `spare` is a document released by parse()
// (see the lazy API below), kept for the next parse() on this thread.
// dumpb's dict keys, as written (quoted and escaped), by object identity.
// The cache holds a reference to each key, so an entry's object cannot be
// freed and its address reused while it is in the cache. A key enters the
// cache the second time it is seen (seen holds no reference: it only
// remembers an address), so that keys seen once cost little.
constexpr size_t ENCODED_KEY_CACHE_SIZE = 1024; // power of two
constexpr size_t ENCODED_KEY_MAX = 64;          // bytes of text
struct EncodedKey {
  PyObject *key = nullptr;
  PyObject *seen = nullptr;
  uint32_t len = 0;
  char text[ENCODED_KEY_MAX];
};

struct ThreadParser {
  parser *ptr = nullptr;
  simdjson::dom::document *spare = nullptr;
  KeyCacheEntry key_cache[KEY_CACHE_SIZE]{};
  KeyCacheEntry value_cache[KEY_CACHE_SIZE]{};
  EncodedKey *encoded_keys = nullptr; // allocated on first use by dumpb
  bool cleanup_registered = false;    // see register_thread_cleanup
  parser *chunk_parser = nullptr;     // for the chunks of parallel streams
  bool chunk_parser_busy = false;
  // fields= through On-Demand: the parser of the chunks of parallel streams,
  // and a DOM parser for the objects and arrays found at the pointers.
  simdjson::ondemand::parser *od_chunk_parser = nullptr;
  bool od_chunk_parser_busy = false;
  parser *snippet_parser = nullptr;
  // The buffer of the last dumps (see OutBuf), kept for the next one: a
  // fresh large allocation is mapped again and faults on every page.
  char *spare_out = nullptr;
  size_t spare_out_cap = 0;
  void free_spare_out() {
    free(spare_out);
    spare_out = nullptr;
    spare_out_cap = 0;
  }
  void clear_encoded_keys() {
    if (encoded_keys != nullptr) {
      for (size_t i = 0; i < ENCODED_KEY_CACHE_SIZE; i++) {
        Py_XDECREF(encoded_keys[i].key);
      }
      delete[] encoded_keys;
      encoded_keys = nullptr;
    }
  }
  ~ThreadParser() {
    delete ptr;
    ptr = nullptr;
    if (!chunk_parser_busy) {
      delete chunk_parser;
      chunk_parser = nullptr;
    }
    if (!od_chunk_parser_busy) {
      delete od_chunk_parser;
      od_chunk_parser = nullptr;
    }
    delete snippet_parser;
    snippet_parser = nullptr;
    delete spare;
    spare = nullptr;
    free_spare_out();
    if (caches_can_decref()) {
      clear_cache(key_cache);
      clear_cache(value_cache);
      clear_encoded_keys();
    }
  }
};
thread_local ThreadParser g_thread_parser;

// Frees this thread's parser, documents and caches (release()).
void release_thread_state() {
  delete g_thread_parser.ptr;
  g_thread_parser.ptr = nullptr;
  if (!g_thread_parser.chunk_parser_busy) {
    delete g_thread_parser.chunk_parser;
    g_thread_parser.chunk_parser = nullptr;
  }
  if (!g_thread_parser.od_chunk_parser_busy) {
    delete g_thread_parser.od_chunk_parser;
    g_thread_parser.od_chunk_parser = nullptr;
  }
  delete g_thread_parser.snippet_parser;
  g_thread_parser.snippet_parser = nullptr;
  delete g_thread_parser.spare;
  g_thread_parser.spare = nullptr;
  g_thread_parser.free_spare_out();
  clear_cache(g_thread_parser.key_cache);
  clear_cache(g_thread_parser.value_cache);
  g_thread_parser.clear_encoded_keys();
}

// The thread-local destructor runs after Python has deleted the thread
// state of an exiting thread, too late to release the cached strings. So
// each thread puts a capsule in its thread state's dict: Python clears that
// dict while the thread state is still valid, and the capsule's destructor
// releases the caches then. It does so only on its own thread (a thread
// state can be cleared from another thread, at finalization).
const char THREAD_CAPSULE[] = "fastsimdjson.thread_state";

void thread_cleanup(PyObject *capsule) {
  if (PyCapsule_GetPointer(capsule, THREAD_CAPSULE) == &g_thread_parser) {
    g_thread_parser.cleanup_registered = false;
    if (caches_can_decref()) {
      release_thread_state();
    }
  }
}

FSJ_NOINLINE void register_thread_cleanup_slow() {
  g_thread_parser.cleanup_registered = true;
  PyObject *dict = PyThreadState_GetDict(); // borrowed
  PyObject *capsule = dict ? PyCapsule_New(&g_thread_parser, THREAD_CAPSULE, thread_cleanup) : nullptr;
  if (capsule == nullptr || PyDict_SetItemString(dict, THREAD_CAPSULE, capsule) < 0) {
    PyErr_Clear(); // without it, the caches of an exiting thread leak, as before
  }
  Py_XDECREF(capsule);
}

inline void register_thread_cleanup() {
  if (!g_thread_parser.cleanup_registered) {
    register_thread_cleanup_slow();
  }
}

inline uint64_t load_u64(const char *p) {
  uint64_t v;
  memcpy(&v, p, 8);
  return v;
}

// The simdjson string buffer is padded, so reading 8 bytes past the start of
// a short string is safe; bytes beyond the string are masked off.
struct KeyWords {
  uint64_t head, tail;
  KeyWords(const char *s, size_t len) {
    if (len >= 8) {
      head = load_u64(s);
      tail = load_u64(s + len - 8);
    } else {
      head = len == 0 ? 0 : load_u64(s) & (~uint64_t(0) >> (64 - len * 8));
      tail = 0;
    }
  }
  inline size_t slot(size_t len) const {
    uint64_t h = (head ^ (tail * 0x9E3779B97F4A7C15ULL) ^ len) * 0xFF51AFD7ED558CCDULL;
    return size_t(h >> 40) & (KEY_CACHE_SIZE - 1);
  }
};

inline bool is_ascii(const char *s, size_t len) {
  size_t i = 0;
  uint64_t acc = 0;
  for (; i + 8 <= len; i += 8) {
    acc |= load_u64(s + i);
  }
  for (; i < len; i++) {
    acc |= uint8_t(s[i]);
  }
  return (acc & 0x8080808080808080ULL) == 0;
}

// Decode non-ASCII UTF-8 that simdjson has already validated.
PyObject *decode_utf8(const char *str, size_t len) {
  const uint8_t *s = reinterpret_cast<const uint8_t *>(str);
  size_t nchars;
  uint8_t maxlead = 0;
  if (len >= 64) {
    nchars = simdutf::count_utf8(str, len);
    for (size_t i = 0; i < len; i++) { // vectorized: no dependency but the max
      maxlead = s[i] > maxlead ? s[i] : maxlead;
    }
  } else {
    nchars = 0;
    for (size_t i = 0; i < len; i++) {
      uint8_t c = s[i];
      nchars += (c & 0xC0) != 0x80;
      maxlead = c > maxlead ? c : maxlead;
    }
  }
  Py_UCS4 maxchar = maxlead >= 0xF0 ? 0x10FFFF : maxlead >= 0xC4 ? 0xFFFF : 0xFF;
  PyObject *u = PyUnicode_New(Py_ssize_t(nchars), maxchar);
  if (u == nullptr) {
    return nullptr;
  }
  const int kind = PyUnicode_KIND(u);
  if (len >= 64) {
    // Long strings: simdutf's SIMD transcoders win despite dispatch overhead.
    size_t n;
    if (kind == PyUnicode_1BYTE_KIND) {
      n = simdutf::convert_valid_utf8_to_latin1(
          str, len, reinterpret_cast<char *>(PyUnicode_1BYTE_DATA(u)));
    } else if (kind == PyUnicode_2BYTE_KIND) {
      n = simdutf::convert_valid_utf8_to_utf16(
          str, len, reinterpret_cast<char16_t *>(PyUnicode_2BYTE_DATA(u)));
    } else {
      n = simdutf::convert_valid_utf8_to_utf32(
          str, len, reinterpret_cast<char32_t *>(PyUnicode_4BYTE_DATA(u)));
    }
    (void)n;
    return u;
  }
  auto decode = [&](auto *out) {
    const uint8_t *p = s, *e = s + len;
    while (p < e) {
      uint32_t c = *p;
      if (c < 0x80) {
        p++;
      } else if (c < 0xE0) {
        c = ((c & 0x1F) << 6) | (p[1] & 0x3F);
        p += 2;
      } else if (c < 0xF0) {
        c = ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        p += 3;
      } else {
        c = ((c & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) |
            (p[3] & 0x3F);
        p += 4;
      }
      *out++ = decltype(+*out)(c);
    }
  };
  if (kind == PyUnicode_1BYTE_KIND) {
    decode(PyUnicode_1BYTE_DATA(u));
  } else if (kind == PyUnicode_2BYTE_KIND) {
    decode(PyUnicode_2BYTE_DATA(u));
  } else {
    decode(PyUnicode_4BYTE_DATA(u));
  }
  return u;
}

// A str from ASCII bytes.
inline PyObject *new_ascii(const char *s, size_t len) {
  PyObject *u = PyUnicode_New(Py_ssize_t(len), 127);
  if (u != nullptr && len != 0) {
    memcpy(PyUnicode_1BYTE_DATA(u), s, len);
  }
  return u;
}

// A str from valid UTF-8: the output of dumps, which never holds a
// surrogate. Faster than PyUnicode_DecodeUTF8, which validates.
inline PyObject *new_from_utf8(const char *s, size_t len) {
  return is_ascii(s, len) ? new_ascii(s, len) : decode_utf8(s, len);
}

// Create a str from UTF-8 (already validated by simdjson).
inline PyObject *make_str(const char *s, size_t len) {
  return is_ascii(s, len) ? new_ascii(s, len) : decode_utf8(s, len);
}

inline void cache_store(KeyCacheEntry &entry, PyObject *u, size_t len, const KeyWords &w) {
  register_thread_cleanup(); // the entry holds a reference: free it at thread exit
  Py_INCREF(u);
  Py_XDECREF(entry.key);
  entry.key = u;
  entry.len = len;
  entry.head = w.head;
  entry.tail = w.tail;
}

inline PyObject *make_key(KeyCacheEntry *cache, const char *s, size_t len) {
  if (len > KEY_CACHE_MAX_LEN) {
    PyObject *u = make_str(s, len);
    if (u != nullptr && PyObject_Hash(u) == -1) {
      Py_DECREF(u);
      return nullptr;
    }
    return u;
  }
  KeyWords w(s, len);
  // `cache` is this thread's table. A thread_local load per key is visible
  // on documents that are mostly objects.
  KeyCacheEntry &entry = cache[w.slot(len)];
  if (entry.len == len && entry.head == w.head && entry.tail == w.tail &&
      entry.key != nullptr &&
      (len <= 16 ||
       memcmp(PyUnicode_1BYTE_DATA(entry.key) + 8, s + 8, len - 16) == 0)) {
    Py_INCREF(entry.key);
    return entry.key;
  }
  bool ascii = is_ascii(s, len);
  PyObject *u = ascii ? new_ascii(s, len) : decode_utf8(s, len);
  // Compute the hash now so that dict insertion (and later lookups) reuse it.
  if (u == nullptr || PyObject_Hash(u) == -1) {
    Py_XDECREF(u);
    return nullptr;
  }
  if (ascii) { // only ASCII keys are cached (their data is the UTF-8 bytes)
    cache_store(entry, u, len, w);
  }
  return u;
}

// Short ASCII string values repeat often ("en", "false", ...): cache them.
inline PyObject *make_value_str(KeyCacheEntry *cache, const char *s, size_t len) {
  if (len > 16) {
    return make_str(s, len);
  }
  KeyWords w(s, len);
  if (((w.head | w.tail) & 0x8080808080808080ULL) != 0) {
    return make_str(s, len);
  }
  KeyCacheEntry &entry = cache[w.slot(len)];
  if (entry.len == len && entry.head == w.head && entry.tail == w.tail &&
      entry.key != nullptr) {
    Py_INCREF(entry.key);
    return entry.key;
  }
  PyObject *u = new_ascii(s, len);
  if (u != nullptr) {
    cache_store(entry, u, len, w);
  }
  return u;
}

// Integers that do not fit in 64 bits. simdjson stores the raw digit text
// (optional leading '-', then digits) in the string buffer, null-terminated.
PyObject *make_bigint(const char *s, size_t len) {
  char *end = nullptr;
  PyObject *n = PyLong_FromString(s, &end, 10);
  if (n == nullptr) {
    return nullptr;
  }
  if (end != s + len) {
    Py_DECREF(n);
    PyErr_SetString(PyExc_RuntimeError, "invalid big integer on tape");
    return nullptr;
  }
  return n;
}

// ---------------------------------------------------------------------------
// Tape walker
// ---------------------------------------------------------------------------
struct Builder {
  const uint64_t *tape;
  const uint8_t *strings;
  KeyCacheEntry *keys;
  KeyCacheEntry *values;

  // Uses the calling thread's string caches.
  explicit Builder(const document &doc)
      : tape(doc.tape.get()), strings(doc.string_buf.get()),
        keys(g_thread_parser.key_cache), values(g_thread_parser.value_cache) {}

  inline const char *str_at(uint64_t word, size_t *len) const {
    size_t idx = size_t(word & simdjson::internal::JSON_VALUE_MASK);
    uint32_t l;
    memcpy(&l, strings + idx, sizeof(l));
    *len = l;
    return reinterpret_cast<const char *>(strings + idx + sizeof(uint32_t));
  }

  // Converts the value at tape[i]; on return, i points past it. Scalars are
  // handled inline so that array/object loops avoid a call per element.
  FSJ_ALWAYS_INLINE PyObject *build(size_t &i) {
    uint64_t word = tape[i];
    uint8_t type = uint8_t(word >> 56);
    switch (type) {
    case '[':
      return build_array(i, word);
    case '{':
      return build_object(i, word);
    case '"': {
      size_t len;
      const char *s = str_at(word, &len);
      i++;
      return make_value_str(values, s, len);
    }
    case 'l': {
      int64_t v;
      memcpy(&v, &tape[i + 1], 8);
      i += 2;
      return PyLong_FromLongLong(v);
    }
    case 'u': {
      uint64_t v = tape[i + 1];
      i += 2;
      return PyLong_FromUnsignedLongLong(v);
    }
    case 'd': {
      double v;
      memcpy(&v, &tape[i + 1], 8);
      i += 2;
      return PyFloat_FromDouble(v);
    }
    case 'Z': {
      size_t len;
      const char *s = str_at(word, &len);
      i++;
      return make_bigint(s, len);
    }
    case 't':
      i++;
      Py_RETURN_TRUE;
    case 'f':
      i++;
      Py_RETURN_FALSE;
    case 'n':
      i++;
      Py_RETURN_NONE;
    default:
      PyErr_Format(PyExc_RuntimeError, "unexpected tape entry %d", int(type));
      return nullptr;
    }
  }

  FSJ_NOINLINE PyObject *build_array(size_t &i, uint64_t word) {
    size_t end = size_t(word & 0xFFFFFFFF); // index after the matching ']'
    size_t count = size_t((word >> 32) & simdjson::internal::JSON_COUNT_MASK);
    i++;
    if (count < simdjson::internal::JSON_COUNT_MASK) {
      PyObject *list = PyList_New(Py_ssize_t(count));
      if (list == nullptr) {
        return nullptr;
      }
      for (size_t k = 0; k < count; k++) {
        PyObject *v = build(i);
        if (v == nullptr) {
          Py_DECREF(list);
          return nullptr;
        }
        PyList_SET_ITEM(list, Py_ssize_t(k), v);
      }
      i = end;
      return list;
    }
    // Saturated count: append until the closing bracket.
    PyObject *list = PyList_New(0);
    if (list == nullptr) {
      return nullptr;
    }
    while (i < end - 1) {
      PyObject *v = build(i);
      if (v == nullptr || PyList_Append(list, v) < 0) {
        Py_XDECREF(v);
        Py_DECREF(list);
        return nullptr;
      }
      Py_DECREF(v);
    }
    i = end;
    return list;
  }

  FSJ_NOINLINE PyObject *build_object(size_t &i, uint64_t word) {
    size_t end = size_t(word & 0xFFFFFFFF);
    size_t count = size_t((word >> 32) & simdjson::internal::JSON_COUNT_MASK);
    i++;
    PyObject *dict = count > 5 ? _PyDict_NewPresized(Py_ssize_t(count)) : PyDict_New();
    if (dict == nullptr) {
      return nullptr;
    }
    while (i < end - 1) {
      size_t len;
      const char *s = str_at(tape[i], &len);
      i++;
      PyObject *key = make_key(keys, s, len);
      if (key == nullptr) {
        Py_DECREF(dict);
        return nullptr;
      }
      PyObject *v = build(i);
      if (v == nullptr) {
        Py_DECREF(key);
        Py_DECREF(dict);
        return nullptr;
      }
      int rc = new_dict_set_item(dict, key, v, reinterpret_cast<PyASCIIObject *>(key)->hash);
      Py_DECREF(key);
      Py_DECREF(v);
      if (rc < 0) {
        Py_DECREF(dict);
        return nullptr;
      }
    }
    i = end;
    return dict;
  }
};

// Tape index of the value that follows the one at i.
inline size_t skip(const uint64_t *tape, size_t i) {
  uint64_t word = tape[i];
  switch (uint8_t(word >> 56)) {
  case '[':
  case '{':
    return size_t(word & 0xFFFFFFFF);
  case 'l':
  case 'u':
  case 'd':
    return i + 2;
  default:
    return i + 1;
  }
}

// Tape index of the closing bracket of the container at start.
inline size_t close_of(const uint64_t *tape, size_t start) {
  return size_t(tape[start] & 0xFFFFFFFF) - 1;
}

size_t count_of(const uint64_t *tape, size_t start) {
  uint64_t word = tape[start];
  size_t count = size_t((word >> 32) & simdjson::internal::JSON_COUNT_MASK);
  if (count < simdjson::internal::JSON_COUNT_MASK) {
    return count;
  }
  // Saturated count: walk the container.
  bool is_object = uint8_t(word >> 56) == '{';
  size_t end = close_of(tape, start);
  size_t n = 0;
  for (size_t i = start + 1; i < end; n++) {
    i = skip(tape, is_object ? i + 1 : i);
  }
  return n;
}

#include "typed.h"

// Replaces a pending json.JSONDecodeError with our subclass, with the same
// message, document and position. Other exceptions are left as they are.
void reraise_decode_error() {
  if (!PyErr_ExceptionMatches(json_JSONDecodeError)) {
    return;
  }
  PyObject *typ, *val, *tb;
  PyErr_Fetch(&typ, &val, &tb);
  PyErr_NormalizeException(&typ, &val, &tb);
  PyObject *msg = PyObject_GetAttrString(val, "msg");
  PyObject *doc = PyObject_GetAttrString(val, "doc");
  PyObject *pos = PyObject_GetAttrString(val, "pos");
  PyObject *exc = msg && doc && pos
                      ? PyObject_CallFunctionObjArgs(JSONDecodeError, msg, doc, pos, nullptr)
                      : nullptr;
  Py_XDECREF(msg);
  Py_XDECREF(doc);
  Py_XDECREF(pos);
  if (exc == nullptr) {
    PyErr_Clear();
    PyErr_Restore(typ, val, tb);
    return;
  }
  Py_XDECREF(typ);
  Py_XDECREF(val);
  Py_XDECREF(tb);
  PyErr_SetObject(JSONDecodeError, exc);
  Py_DECREF(exc);
}

// simdjson rejected the document. json.loads decides the outcome: return its
// value when it accepts the text, or raise its error (JSONDecodeError as our
// subclass; any other exception, such as UnicodeDecodeError, unchanged).
// With first_keys, an object keeps the first value of a repeated key, as
// fields= reads it.
PyObject *fallback_loads(PyObject *original, bool first_keys = false) {
  // json.loads does not accept memoryview.
  PyObject *arg = PyMemoryView_Check(original) ? PyBytes_FromObject(original)
                                               : Py_NewRef(original);
  if (arg == nullptr) {
    return nullptr;
  }
  PyObject *parsed = PyObject_CallOneArg(first_keys ? json_first_loads : json_loads, arg);
  Py_DECREF(arg);
  if (parsed == nullptr) {
    reraise_decode_error();
  }
  return parsed;
}

// Documents larger than this are parsed with a parser that is then released,
// so that one huge document does not pin its buffers for the process lifetime.
constexpr size_t MAX_RETAINED_CAPACITY = size_t(64) << 20;

// The padded parse reads SIMDJSON_PADDING bytes past the last byte. That is
// safe when the read stays on the same page. Otherwise the unpadded DOM entry
// point is used: it does not copy the document and does not read past len.
bool needs_unpadded(const char *buf, size_t len) {
#if defined(__SANITIZE_ADDRESS__)
  // AddressSanitizer reports the in-page read past the end of the buffer.
  return true;
#endif
  return len == 0 ||
         ((reinterpret_cast<uintptr_t>(buf + len - 1) % g_page_size) +
              simdjson::SIMDJSON_PADDING >=
          g_page_size);
}

// Parses buf with this thread's parser into d (the parser's own document
// for loads, a document of its own for parse).
simdjson::error_code parse_into(document &d, const char *buf, size_t len) {
  const uint8_t *u = reinterpret_cast<const uint8_t *>(buf);
  return needs_unpadded(buf, len)
             ? g_thread_parser.ptr->parse_into_document_unpadded(d, u, len).error()
             : g_thread_parser.ptr->parse_into_document(d, u, len, false).error();
}

bool ensure_parser() {
  if (g_thread_parser.ptr != nullptr) {
    return true;
  }
  register_thread_cleanup();
  g_thread_parser.ptr = new (std::nothrow) parser();
  if (g_thread_parser.ptr == nullptr) {
    PyErr_NoMemory();
    return false;
  }
  // Keep integers that do not fit in 64 bits on the tape as digit strings,
  // instead of failing the parse and reprocessing the document.
  g_thread_parser.ptr->number_as_string(true);
  return true;
}

void release_parser() {
  delete g_thread_parser.ptr;
  g_thread_parser.ptr = nullptr;
}

void release_large_parser() {
  if (g_thread_parser.ptr != nullptr &&
      g_thread_parser.ptr->capacity() > MAX_RETAINED_CAPACITY) {
    release_parser();
  }
}

// The same for the parser of the slices of parallel streams, after a run: a
// long record would otherwise keep a large parser in every thread that met
// one, including the pool's workers, which live as long as the process.
#ifdef Py_GIL_DISABLED
void release_large_chunk_parser() {
  parser *p = g_thread_parser.chunk_parser;
  if (p != nullptr && !g_thread_parser.chunk_parser_busy && p->capacity() > MAX_RETAINED_CAPACITY) {
    delete p;
    g_thread_parser.chunk_parser = nullptr;
  }
  simdjson::ondemand::parser *q = g_thread_parser.od_chunk_parser;
  if (q != nullptr && !g_thread_parser.od_chunk_parser_busy &&
      q->capacity() > MAX_RETAINED_CAPACITY) {
    delete q;
    g_thread_parser.od_chunk_parser = nullptr;
  }
  parser *r = g_thread_parser.snippet_parser;
  if (r != nullptr && r->capacity() > MAX_RETAINED_CAPACITY) {
    delete r;
    g_thread_parser.snippet_parser = nullptr;
  }
}
#endif

// Suspend the cyclic GC while building: the new containers cannot form
// cycles, and collections triggered by the many allocations are wasted work.
// PyGC_Disable is process-global, so free-threaded builds leave GC alone.
PyObject *build_with_gc_paused(const document &doc, size_t i) {
#ifndef Py_GIL_DISABLED
  int gc_was_enabled = PyGC_Disable();
#endif
  PyObject *res = Builder(doc).build(i);
#ifndef Py_GIL_DISABLED
  if (gc_was_enabled) {
    PyGC_Enable();
  }
#endif
  return res;
}

PyObject *parse_buffer(const char *buf, size_t len, PyObject *original) {
  if (!ensure_parser()) {
    return nullptr;
  }
  if (parse_into(g_thread_parser.ptr->doc, buf, len)) {
    // Drop a huge parser before the json.loads rescan allocates again.
    release_large_parser();
    return fallback_loads(original);
  }
  PyObject *res = build_with_gc_paused(g_thread_parser.ptr->doc, 1); // skip the root entry
  release_large_parser();
  return res;
}

// ---------------------------------------------------------------------------
// Compressed input (src/compressed.h). Every function that reads JSON from a
// buffer (not a str) decompresses gzip or zstd input first.
// ---------------------------------------------------------------------------

// The format of the bytes of arg, from their first bytes: codec::none for a
// str, an object that is not a contiguous buffer, or uncompressed data.
compressed::codec input_codec(PyObject *arg) {
  if (PyBytes_Check(arg)) {
    return compressed::detect(PyBytes_AS_STRING(arg), size_t(PyBytes_GET_SIZE(arg)));
  }
  if (PyUnicode_Check(arg) || !PyObject_CheckBuffer(arg)) {
    return compressed::codec::none;
  }
  Py_buffer view;
  if (PyObject_GetBuffer(arg, &view, PyBUF_SIMPLE) < 0) {
    PyErr_Clear(); // a strided memoryview: the caller reports it
    return compressed::codec::none;
  }
  // Only the first bytes: a bytearray written by another thread meanwhile is
  // copied before it is decompressed (decompressed_input).
  compressed::codec c = compressed::detect(static_cast<const char *>(view.buf),
                                           view.len < 4 ? size_t(view.len) : 4);
  PyBuffer_Release(&view);
  return c;
}

// The bytes of arg decompressed (gzip or zstd: a new bytes object) on up to
// `threads` threads, or a new reference to arg if it is not compressed;
// nullptr after an error (ValueError for corrupted data).
PyObject *decompressed_input(PyObject *arg, size_t threads, size_t max_size = SIZE_MAX) {
  compressed::codec c = input_codec(arg);
  if (c == compressed::codec::none) {
    return Py_NewRef(arg);
  }
  // bytes and an mmap are read in place; a bytearray or a memoryview, which
  // another thread could change or resize while we read, is copied first.
  PyObject *source = PyBytes_Check(arg) || !(PyByteArray_Check(arg) || PyMemoryView_Check(arg))
                         ? Py_NewRef(arg)
                         : PyBytes_FromObject(arg);
  if (source == nullptr) {
    return nullptr;
  }
  Py_buffer view;
  if (PyObject_GetBuffer(source, &view, PyBUF_SIMPLE) < 0) {
    Py_DECREF(source);
    return nullptr;
  }
  PyObject *r = decompress_buffer(static_cast<const char *>(view.buf), size_t(view.len),
                                  compressed::detect(static_cast<const char *>(view.buf),
                                                     size_t(view.len)),
                                  threads, max_size);
  PyBuffer_Release(&view);
  Py_DECREF(source);
  return r;
}

// decompress(data, /, *, max_size=None, threads=None)
PyObject *take_threads(PyObject *kwargs, Py_ssize_t *threads, bool *given);
PyObject *decompress(PyObject *, PyObject *args, PyObject *kwargs) {
  Py_ssize_t threads;
  bool given;
  PyObject *rest = take_threads(kwargs, &threads, &given);
  if (rest == nullptr && PyErr_Occurred()) {
    return nullptr;
  }
  static const char *kwlist[] = {"", "max_size", nullptr};
  PyObject *data, *max_obj = Py_None;
  int ok = PyArg_ParseTupleAndKeywords(args, rest, "O|$O:decompress",
                                       const_cast<char **>(kwlist), &data, &max_obj);
  Py_XDECREF(rest);
  if (!ok) {
    return nullptr;
  }
  size_t max_size = SIZE_MAX;
  if (max_obj != Py_None) {
    Py_ssize_t m = PyNumber_AsSsize_t(max_obj, PyExc_OverflowError);
    if (m == -1 && PyErr_Occurred()) {
      return nullptr;
    }
    if (m < 0) {
      PyErr_SetString(PyExc_ValueError, "max_size must be at least 0");
      return nullptr;
    }
    max_size = size_t(m);
  }
  if (PyUnicode_Check(data) || !PyObject_CheckBuffer(data)) {
    PyErr_Format(PyExc_TypeError, "Input must be bytes, bytearray or memoryview, not %.200s",
                 Py_TYPE(data)->tp_name);
    return nullptr;
  }
  if (input_codec(data) == compressed::codec::none) {
    PyErr_SetString(PyExc_ValueError, "data is neither gzip nor zstd");
    return nullptr;
  }
  return decompressed_input(data, given ? size_t(threads) : 1, max_size);
}

// _decompressed(data, max_size, threads): data decompressed, or data itself
// when it is neither gzip nor zstd (for load_url).
PyObject *decompressed_private(PyObject *, PyObject *args) {
  PyObject *data;
  Py_ssize_t max_size, threads;
  if (!PyArg_ParseTuple(args, "Onn:_decompressed", &data, &max_size, &threads)) {
    return nullptr;
  }
  return decompressed_input(data, threads < 1 ? 1 : size_t(threads),
                            max_size < 0 ? SIZE_MAX : size_t(max_size));
}

// Calls Parse on the bytes of arg (bytes, str, bytearray or memoryview),
// decompressed first if they are gzip or zstd.
template <class F>
PyObject *with_input_f(PyObject *arg, F &&Parse) {
  if (PyBytes_Check(arg) ? compressed::detect(PyBytes_AS_STRING(arg),
                                              size_t(PyBytes_GET_SIZE(arg))) !=
                               compressed::codec::none
                         : !PyUnicode_Check(arg) && input_codec(arg) != compressed::codec::none) {
    PyObject *d = decompressed_input(arg, 1);
    if (d == nullptr) {
      return nullptr;
    }
    PyObject *r = Parse(PyBytes_AS_STRING(d), size_t(PyBytes_GET_SIZE(d)), d);
    Py_DECREF(d);
    return r;
  }
  if (PyBytes_Check(arg)) {
    return Parse(PyBytes_AS_STRING(arg), size_t(PyBytes_GET_SIZE(arg)), arg);
  }
  if (PyUnicode_Check(arg)) {
    Py_ssize_t len;
    const char *s = PyUnicode_AsUTF8AndSize(arg, &len);
    if (s == nullptr) {
      return nullptr;
    }
    return Parse(s, size_t(len), arg);
  }
  if (PyByteArray_Check(arg) || PyMemoryView_Check(arg)) {
    if (PyMemoryView_Check(arg) &&
        !PyBuffer_IsContiguous(PyMemoryView_GET_BUFFER(arg), 'C')) {
      PyErr_SetString(PyExc_TypeError, "memoryview must be contiguous");
      return nullptr;
    }
#ifdef Py_GIL_DISABLED
    // No GIL: another thread can resize the bytearray or retarget the view
    // while it is read. Copy, then parse the copy. bytes and str are immutable.
    PyObject *copy = PyBytes_FromObject(arg);
    if (copy == nullptr) {
      return nullptr;
    }
    PyObject *res = Parse(PyBytes_AS_STRING(copy), size_t(PyBytes_GET_SIZE(copy)), arg);
    Py_DECREF(copy);
    return res;
#else
    if (PyByteArray_Check(arg)) {
      return Parse(PyByteArray_AS_STRING(arg), size_t(PyByteArray_GET_SIZE(arg)), arg);
    }
    Py_buffer *view = PyMemoryView_GET_BUFFER(arg);
    return Parse(static_cast<const char *>(view->buf), size_t(view->len), arg);
#endif
  }
  PyErr_Format(PyExc_TypeError,
               "Input must be bytes, bytearray, memoryview, or str, not %.200s",
               Py_TYPE(arg)->tp_name);
  return nullptr;
}

template <PyObject *(*Parse)(const char *, size_t, PyObject *)>
PyObject *with_input(PyObject *arg) {
  return with_input_f(arg, Parse);
}

// loads(data, type=T): the document as an instance of T.
PyObject *parse_typed(const char *buf, size_t len, PyObject *original, PyObject *plan) {
  if (!ensure_parser()) {
    return nullptr;
  }
  if (parse_into(g_thread_parser.ptr->doc, buf, len)) {
    release_large_parser();
    PyObject *value = fallback_loads(original);
    if (value == nullptr) {
      return nullptr;
    }
    PyObject *r = typed_convert(value, plan);
    Py_DECREF(value);
    return r;
  }
  // The decoding runs the user's code (__post_init__, an enum's _missing_,
  // default factories), which may call loads on this thread: that call must
  // not parse into the document being read, nor free it (release()). So the
  // parser is taken from the thread while it is read; such a call makes a
  // parser of its own, and the smaller of the two is kept.
  parser *p = g_thread_parser.ptr;
  g_thread_parser.ptr = nullptr;
  PyObject *res = typed_build(p->doc, plan);
  if (g_thread_parser.ptr == nullptr) {
    g_thread_parser.ptr = p;
  } else if (g_thread_parser.ptr->capacity() > p->capacity()) {
    std::swap(g_thread_parser.ptr, p);
    delete p;
  } else {
    delete p;
  }
  release_large_parser();
  return res;
}

// fields= (see compile_fields, defined below with the streams).
struct Fields;
Fields *compile_fields(PyObject *spec, PyObject *dflt);
void free_fields(Fields *f);
PyObject *extract_fields_gc_paused(const document &doc, const Fields &f);
PyObject *extract_fields_py(PyObject *value, const Fields &f);

// loads(data, fields=...): the values at the pointers of the document.
// The document is parsed (and validated) in full; only the values found
// become Python objects. A document that simdjson rejects goes to json, as
// with loads, and the fields are taken from its value.
PyObject *parse_fields(const char *buf, size_t len, PyObject *original, const Fields &f) {
  if (!ensure_parser()) {
    return nullptr;
  }
  if (parse_into(g_thread_parser.ptr->doc, buf, len)) {
    release_large_parser();
    PyObject *value = fallback_loads(original, true);
    if (value == nullptr) {
      return nullptr;
    }
    PyObject *r = extract_fields_py(value, f);
    Py_DECREF(value);
    return r;
  }
  PyObject *r = extract_fields_gc_paused(g_thread_parser.ptr->doc, f);
  release_large_parser();
  return r;
}

// The keywords of loads, load and load_file: type=, fields= and default=.
struct LoadOptions {
  PyObject *plan = nullptr; // a new reference: the type's plan, or Py_None
  Fields *fields = nullptr; // owned: fields=, or nullptr

  ~LoadOptions() {
    Py_XDECREF(plan);
    free_fields(fields);
  }
};

// Reads the keywords of a function that takes one positional argument;
// false after an error.
bool take_options(const char *fname, Py_ssize_t nargs, PyObject *const *args,
                  PyObject *kwnames, LoadOptions &o) {
  if (nargs != 1) {
    PyErr_Format(PyExc_TypeError, "%s() takes exactly one positional argument (%zd given)",
                 fname, nargs);
    return false;
  }
  PyObject *type = Py_None, *spec = Py_None, *dflt = nullptr;
  if (kwnames != nullptr) {
    for (Py_ssize_t k = 0; k < PyTuple_GET_SIZE(kwnames); k++) {
      PyObject *name = PyTuple_GET_ITEM(kwnames, k);
      if (PyUnicode_CompareWithASCIIString(name, "type") == 0) {
        type = args[nargs + k];
      } else if (PyUnicode_CompareWithASCIIString(name, "fields") == 0) {
        spec = args[nargs + k];
      } else if (PyUnicode_CompareWithASCIIString(name, "default") == 0) {
        dflt = args[nargs + k];
      } else {
        PyErr_Format(PyExc_TypeError, "%s() got an unexpected keyword argument '%U'", fname,
                     name);
        return false;
      }
    }
  }
  if (spec == Py_None) {
    if (dflt != nullptr) {
      PyErr_SetString(PyExc_TypeError, "default requires fields");
      return false;
    }
  } else if (type != Py_None) {
    PyErr_SetString(PyExc_ValueError, "type cannot be combined with fields");
    return false;
  } else {
    o.fields = compile_fields(spec, dflt);
    if (o.fields == nullptr) {
      return false;
    }
  }
  o.plan = type == Py_None ? Py_NewRef(Py_None) : get_plan(type);
  return o.plan != nullptr;
}

// Parses data (a new reference, or nullptr after an error) with the
// options, then releases it.
PyObject *parse_with_options(PyObject *data, const LoadOptions &o) {
  PyObject *r = nullptr;
  if (data == nullptr) {
    return nullptr;
  }
  if (o.fields != nullptr) {
    const Fields &f = *o.fields;
    r = with_input_f(data, [&f](const char *b, size_t n, PyObject *x) {
      return parse_fields(b, n, x, f);
    });
  } else if (o.plan == Py_None) {
    r = with_input_f(data, parse_buffer);
  } else {
    PyObject *plan = o.plan;
    r = with_input_f(data, [plan](const char *b, size_t n, PyObject *x) {
      return parse_typed(b, n, x, plan);
    });
  }
  Py_DECREF(data);
  return r;
}

PyObject *loads(PyObject *, PyObject *const *args, Py_ssize_t nargs, PyObject *kwnames) {
  if (nargs == 1 && kwnames == nullptr) {
    return with_input<parse_buffer>(args[0]);
  }
  LoadOptions o;
  if (!take_options("loads", nargs, args, kwnames, o)) {
    return nullptr;
  }
  return parse_with_options(Py_NewRef(args[0]), o);
}

// ---------------------------------------------------------------------------
// Lazy API: parse() keeps the simdjson document and returns proxies over its
// tape (Object, Array). Python objects are created only for the values that
// are accessed. Each document owns its tape and string buffer, so it stays
// valid while the thread's parser goes on to parse other documents.
// ---------------------------------------------------------------------------
#if PY_VERSION_HEX < 0x030D0000
#define Py_BEGIN_CRITICAL_SECTION(op) {
#define Py_END_CRITICAL_SECTION() }
#endif

PyTypeObject *DocumentType = nullptr;
PyTypeObject *ObjectType = nullptr;
PyTypeObject *ArrayType = nullptr;
PyTypeObject *IterType = nullptr;

struct DocumentObject {
  PyObject_HEAD
  document *doc;
  bool copied; // made by copy_document, freed by free_copy
};

// fastsimdjson.Object and fastsimdjson.Array.
struct ProxyObject {
  PyObject_HEAD
  DocumentObject *owner;
  size_t start; // tape index of '{' or '['
  // Array: (index << 32) | tape position of the element last reached by
  // subscripting (0: none), so that a loop over a[i] is linear.
  std::atomic<uint64_t> cursor;
};

enum IterKind { ITER_ELEMENTS, ITER_KEYS, ITER_VALUES, ITER_ITEMS };

struct IterObject {
  PyObject_HEAD
  DocumentObject *owner;
  size_t pos; // tape index of the next element or key
  size_t end; // tape index of the closing bracket
  IterKind kind;
};

// Keep one released document per thread for the next parse(), unless it is
// large or the interpreter is going away.
void give_back(document *d) {
  if (g_thread_parser.spare == nullptr && caches_can_decref() &&
      d->capacity() <= MAX_RETAINED_CAPACITY) {
    g_thread_parser.spare = d;
  } else {
    delete d;
  }
}

inline const uint64_t *tape_of(DocumentObject *owner) {
  return owner->doc->tape.get();
}

PyObject *new_proxy(PyTypeObject *type, DocumentObject *owner, size_t start) {
  ProxyObject *p = PyObject_New(ProxyObject, type);
  if (p == nullptr) {
    return nullptr;
  }
  Py_INCREF(owner);
  p->owner = owner;
  p->start = start;
  new (&p->cursor) std::atomic<uint64_t>(0);
  return reinterpret_cast<PyObject *>(p);
}

// The value at tape index i: a proxy for a container, a Python object
// otherwise.
PyObject *value_at(DocumentObject *owner, size_t i) {
  switch (uint8_t(tape_of(owner)[i] >> 56)) {
  case '{':
    return new_proxy(ObjectType, owner, i);
  case '[':
    return new_proxy(ArrayType, owner, i);
  default:
    return Builder(*owner->doc).build(i);
  }
}

// Tape index of the value of the first field named key in the object at
// start, or 0.
size_t find_key_in(const uint64_t *tape, const uint8_t *strings, size_t start,
                   const char *key, size_t len) {
  size_t end = close_of(tape, start);
  for (size_t i = start + 1; i < end; i = skip(tape, i + 1)) {
    size_t idx = size_t(tape[i] & simdjson::internal::JSON_VALUE_MASK);
    uint32_t l;
    memcpy(&l, strings + idx, sizeof(l));
    if (l == len && memcmp(strings + idx + sizeof(uint32_t), key, len) == 0) {
      return i + 1;
    }
  }
  return 0;
}

size_t find_key(DocumentObject *owner, size_t start, const char *key,
                size_t len) {
  return find_key_in(tape_of(owner), owner->doc->string_buf.get(), start, key, len);
}

// Tape index of element k of an array, starting from element j at tape
// index i, or 0 when the array, which closes at `end`, is shorter.
size_t walk_to(const uint64_t *tape, size_t i, size_t j, size_t k, size_t end) {
  for (; j < k && i < end; j++) {
    i = skip(tape, i);
  }
  return i < end ? i : 0;
}

// Tape index of element k of the array a, or 0.
size_t find_index(ProxyObject *a, size_t k) {
  const uint64_t *tape = tape_of(a->owner);
  uint64_t c = a->cursor.load(std::memory_order_relaxed);
  bool resume = c != 0 && size_t(c >> 32) <= k;
  size_t i = walk_to(tape, resume ? size_t(c & 0xFFFFFFFF) : a->start + 1,
                     resume ? size_t(c >> 32) : 0, k, close_of(tape, a->start));
  if (i != 0) {
    a->cursor.store((uint64_t(k) << 32) | i, std::memory_order_relaxed);
  }
  return i;
}

// Follows a JSON Pointer (RFC 6901) from the value at tape index i.
PyObject *at_pointer(DocumentObject *owner, size_t i, PyObject *arg) {
  Py_ssize_t plen;
  const char *p = PyUnicode_Check(arg) ? PyUnicode_AsUTF8AndSize(arg, &plen)
                                       : nullptr;
  if (p == nullptr) {
    if (!PyErr_Occurred()) {
      PyErr_SetString(PyExc_TypeError, "JSON pointer must be a str");
    }
    return nullptr;
  }
  if (plen > 0 && p[0] != '/') {
    PyErr_Format(PyExc_ValueError, "invalid JSON pointer: %R", arg);
    return nullptr;
  }
  const uint64_t *tape = tape_of(owner);
  const char *end = p + plen;
  const char *cur = p;
  std::string token;
  while (cur < end) {
    cur++; // '/'
    const char *stop = static_cast<const char *>(memchr(cur, '/', size_t(end - cur)));
    if (stop == nullptr) {
      stop = end;
    }
    token.assign(cur, size_t(stop - cur));
    cur = stop;
    for (size_t t = token.find('~'); t != std::string::npos; t = token.find('~', t + 1)) {
      if (t + 1 >= token.size() || (token[t + 1] != '0' && token[t + 1] != '1')) {
        PyErr_Format(PyExc_ValueError, "invalid JSON pointer: %R", arg);
        return nullptr;
      }
      token.replace(t, 2, token[t + 1] == '0' ? "~" : "/");
    }
    uint8_t type = uint8_t(tape[i] >> 56);
    if (type == '{') {
      size_t v = find_key(owner, i, token.data(), token.size());
      if (v == 0) {
        PyObject *k = PyUnicode_FromStringAndSize(token.data(), Py_ssize_t(token.size()));
        if (k != nullptr) {
          PyErr_SetObject(PyExc_KeyError, k);
          Py_DECREF(k);
        }
        return nullptr;
      }
      i = v;
    } else if (type == '[') {
      bool digits = !token.empty() && (token.size() == 1 || token[0] != '0') &&
                    token.size() <= 10;
      size_t k = 0;
      for (char ch : token) {
        digits = digits && ch >= '0' && ch <= '9';
        k = k * 10 + size_t(ch - '0');
      }
      if (!digits) {
        PyErr_Format(PyExc_IndexError, "invalid array index in JSON pointer: %R", arg);
        return nullptr;
      }
      i = walk_to(tape, i + 1, 0, k, close_of(tape, i));
      if (i == 0) {
        PyErr_Format(PyExc_IndexError, "array index out of range in JSON pointer: %R", arg);
        return nullptr;
      }
    } else {
      PyErr_Format(PyExc_ValueError, "JSON pointer %R goes through a scalar", arg);
      return nullptr;
    }
  }
  return value_at(owner, i);
}

// --- fields= ------------------------------------------------------------------
// loads_many(data, fields=...) and map_many(fn, data, fields=...): instead of
// each document, the values at some JSON Pointers, found on the tape. Only
// these values become Python objects.

struct FieldStep {
  std::string key;
  size_t index;    // the token as an array index, or SIZE_MAX
  PyObject *name;  // the token as a str (documents that json decoded)
};

// The pointers as a tree, for the On-Demand walk (see od_walk): a node per
// step, its children the next steps, and the fields that end there.
struct FieldNode {
  std::string key;
  size_t index = SIZE_MAX;     // the step as an array index, or SIZE_MAX
  std::vector<size_t> ends;    // the fields whose pointer ends here
  std::vector<FieldNode> kids;
  size_t index_kids = 0;       // kids whose step is an array index
};

struct Fields {
  std::vector<std::vector<FieldStep>> paths;
  std::vector<size_t> shared; // leading steps in common with the previous path
  size_t depth = 0;           // steps of the longest path
  bool single = false;        // fields was one str: the value, not a tuple
  PyObject *dflt = nullptr;   // the value of a missing field
  FieldNode root;
  // The On-Demand walk applies: no pointer is the whole document or leads
  // into the value of another (a node is either an end or has kids).
  bool on_demand = true;

  ~Fields() {
    for (auto &p : paths) {
      for (auto &s : p) {
        Py_XDECREF(s.name);
      }
    }
    Py_XDECREF(dflt);
  }
};

void free_fields(Fields *f) {
  delete f;
}

// Appends the steps of the JSON Pointer `arg` to `path`.
bool compile_pointer(PyObject *arg, std::vector<FieldStep> &path) {
  Py_ssize_t plen;
  const char *p = PyUnicode_Check(arg) ? PyUnicode_AsUTF8AndSize(arg, &plen) : nullptr;
  if (p == nullptr) {
    if (!PyErr_Occurred()) {
      PyErr_Format(PyExc_TypeError, "JSON pointers must be str, not %.200s",
                   Py_TYPE(arg)->tp_name);
    }
    return false;
  }
  if (plen > 0 && p[0] != '/') {
    PyErr_Format(PyExc_ValueError, "invalid JSON pointer: %R", arg);
    return false;
  }
  const char *end = p + plen;
  for (const char *cur = p; cur < end;) {
    cur++; // '/'
    const char *stop = static_cast<const char *>(memchr(cur, '/', size_t(end - cur)));
    if (stop == nullptr) {
      stop = end;
    }
    std::string token(cur, size_t(stop - cur));
    cur = stop;
    for (size_t t = token.find('~'); t != std::string::npos; t = token.find('~', t + 1)) {
      if (t + 1 >= token.size() || (token[t + 1] != '0' && token[t + 1] != '1')) {
        PyErr_Format(PyExc_ValueError, "invalid JSON pointer: %R", arg);
        return false;
      }
      token.replace(t, 2, token[t + 1] == '0' ? "~" : "/");
    }
    bool digits = !token.empty() && (token.size() == 1 || token[0] != '0') &&
                  token.size() <= 18;
    size_t k = 0;
    for (char ch : token) {
      digits = digits && ch >= '0' && ch <= '9';
      k = k * 10 + size_t(ch - '0');
    }
    PyObject *name = PyUnicode_FromStringAndSize(token.data(), Py_ssize_t(token.size()));
    if (name == nullptr) {
      return false;
    }
    path.push_back(FieldStep{std::move(token), digits ? k : SIZE_MAX, name});
  }
  return true;
}

// Adds the pointer `path`, numbered id, to the tree.
void tree_add(FieldNode &root, const std::vector<FieldStep> &path, size_t id) {
  FieldNode *node = &root;
  for (const FieldStep &step : path) {
    FieldNode *next = nullptr;
    for (FieldNode &k : node->kids) {
      if (k.key == step.key) {
        next = &k;
        break;
      }
    }
    if (next == nullptr) {
      node->kids.emplace_back();
      next = &node->kids.back();
      next->key = step.key;
      next->index = step.index;
      node->index_kids += step.index != SIZE_MAX;
    }
    node = next;
  }
  node->ends.push_back(id);
}

// Whether the On-Demand walk applies to the complete tree: no pointer is
// the whole document or leads into the value of another.
bool tree_on_demand(const FieldNode &root) {
  std::vector<const FieldNode *> todo{&root};
  while (!todo.empty()) {
    const FieldNode *node = todo.back();
    todo.pop_back();
    if (!node->ends.empty() && (!node->kids.empty() || node == &root)) {
      return false;
    }
    for (const FieldNode &k : node->kids) {
      todo.push_back(&k);
    }
  }
  return true;
}

// The fields of `spec` (a JSON Pointer, or a list or tuple of them), or
// nullptr with an exception.
Fields *compile_fields(PyObject *spec, PyObject *dflt) {
  Fields *f = new (std::nothrow) Fields();
  if (f == nullptr) {
    PyErr_NoMemory();
    return nullptr;
  }
  f->dflt = Py_NewRef(dflt != nullptr ? dflt : Py_None);
  f->single = PyUnicode_Check(spec);
  PyObject *seq = f->single ? PyTuple_Pack(1, spec)
                  : PyList_Check(spec) || PyTuple_Check(spec)
                      ? PySequence_Tuple(spec)
                      : nullptr;
  if (seq == nullptr) {
    if (!PyErr_Occurred()) {
      PyErr_Format(PyExc_TypeError,
                   "fields must be a JSON pointer (str) or a list or tuple of them, not %.200s",
                   Py_TYPE(spec)->tp_name);
    }
    delete f;
    return nullptr;
  }
  for (Py_ssize_t n = 0; n < PyTuple_GET_SIZE(seq); n++) {
    f->paths.emplace_back();
    if (!compile_pointer(PyTuple_GET_ITEM(seq, n), f->paths.back())) {
      Py_DECREF(seq);
      delete f;
      return nullptr;
    }
    const std::vector<FieldStep> &path = f->paths.back();
    size_t common = 0;
    if (n > 0) {
      const std::vector<FieldStep> &prev = f->paths[size_t(n) - 1];
      while (common < path.size() && common < prev.size() &&
             path[common].key == prev[common].key) {
        common++;
      }
    }
    f->shared.push_back(common);
    f->depth = std::max(f->depth, path.size());
    tree_add(f->root, path, size_t(n));
  }
  Py_DECREF(seq);
  f->on_demand = tree_on_demand(f->root);
  return f;
}

// The fields of the document on the tape (root at index 1).
PyObject *extract_fields(const document &doc, const Fields &f) {
  const uint64_t *tape = doc.tape.get();
  const uint8_t *strings = doc.string_buf.get();
  Builder b(doc);
  size_t n = f.paths.size();
  PyObject *tuple = f.single ? nullptr : PyTuple_New(Py_ssize_t(n));
  if (!f.single && tuple == nullptr) {
    return nullptr;
  }
  // pos[d]: tape index reached after d steps of the previous path, which
  // reached `reached` steps; paths that share a prefix walk it once.
  size_t stack[16];
  std::vector<size_t> heap;
  size_t *pos = stack;
  if (f.depth + 1 > 16) {
    heap.resize(f.depth + 1);
    pos = heap.data();
  }
  pos[0] = 1;
  size_t reached = 0;
  for (size_t p = 0; p < n; p++) {
    const std::vector<FieldStep> &path = f.paths[p];
    size_t d = std::min(f.shared[p], reached);
    size_t i = pos[d];
    for (; d < path.size(); d++) {
      uint8_t type = uint8_t(tape[i] >> 56);
      const FieldStep &s = path[d];
      if (type == '{') {
        i = find_key_in(tape, strings, i, s.key.data(), s.key.size());
      } else if (type == '[' && s.index != SIZE_MAX) {
        i = walk_to(tape, i + 1, 0, s.index, close_of(tape, i));
      } else {
        i = 0;
      }
      if (i == 0) {
        break;
      }
      pos[d + 1] = i;
    }
    reached = d;
    PyObject *v;
    if (d == path.size()) {
      v = b.build(i);
      if (v == nullptr) {
        Py_XDECREF(tuple);
        return nullptr;
      }
    } else {
      v = Py_NewRef(f.dflt);
    }
    if (f.single) {
      return v;
    }
    PyTuple_SET_ITEM(tuple, Py_ssize_t(p), v);
  }
  return tuple;
}

PyObject *extract_fields_gc_paused(const document &doc, const Fields &f) {
#ifndef Py_GIL_DISABLED
  int gc_was_enabled = PyGC_Disable();
#endif
  PyObject *res = extract_fields(doc, f);
#ifndef Py_GIL_DISABLED
  if (gc_was_enabled) {
    PyGC_Enable();
  }
#endif
  return res;
}

// The fields of a document that json decoded into Python objects.
PyObject *extract_fields_py(PyObject *value, const Fields &f) {
  size_t n = f.paths.size();
  PyObject *tuple = f.single ? nullptr : PyTuple_New(Py_ssize_t(n));
  if (!f.single && tuple == nullptr) {
    return nullptr;
  }
  for (size_t p = 0; p < n; p++) {
    PyObject *v = value; // borrowed
    for (const FieldStep &s : f.paths[p]) {
      if (PyDict_Check(v)) {
        v = PyDict_GetItemWithError(v, s.name);
        if (v == nullptr && PyErr_Occurred()) {
          Py_XDECREF(tuple);
          return nullptr;
        }
      } else if (PyList_Check(v) && s.index != SIZE_MAX &&
                 s.index < size_t(PyList_GET_SIZE(v))) {
        v = PyList_GET_ITEM(v, Py_ssize_t(s.index));
      } else {
        v = nullptr;
      }
      if (v == nullptr) {
        break;
      }
    }
    v = Py_NewRef(v != nullptr ? v : f.dflt);
    if (f.single) {
      return v;
    }
    PyTuple_SET_ITEM(tuple, Py_ssize_t(p), v);
  }
  return tuple;
}

// --- where= -------------------------------------------------------------------
// loads_many, parse_many, map_many and count_many(data, where=...): only the
// documents that satisfy a condition, checked on the tape before any Python
// object is made. where is a dict {pointer: condition} whose conditions must
// all hold, or a list of such dicts, one of which must hold. A condition is
// a value (equality), an (operator, operand) tuple or a list of such tuples
// (all must hold). Values compare as in JSON: true is not 1, a number never
// equals a string; ints and floats compare exactly. A missing value fails
// every condition but ("exists", False).

struct WhereValue {
  enum Kind : uint8_t { null, boolean, i64, u64, dbl, str } kind = null;
  bool b = false;
  int64_t i = 0;
  uint64_t u = 0;
  double d = 0;
  // An int beyond 64 bits is d, its nearest double, and the sign of d - int:
  // a double of the tape equal to d compares as this sign.
  int round_sign = 0;
  std::string digits; // an int: its decimal digits (with '-'), for bigints of the tape
  std::string s;
  PyObject *py = nullptr; // the operand, for documents that json decoded
};

struct WhereCond {
  enum Op : uint8_t { eq, ne, lt, le, gt, ge, in, not_in, exists, startswith } op = eq;
  WhereValue v;
  std::vector<WhereValue> set; // in, not in
};

struct WhereClause {
  std::vector<FieldStep> path;
  std::vector<WhereCond> conds;
};

struct Filter {
  std::vector<std::vector<WhereClause>> any; // any of these, all of each
  std::vector<const WhereClause *> clauses;  // all of them, numbered
  // On-Demand (see od_walk): the pointers of the fields (numbered from 0)
  // and of the clauses (numbered from nfields), in one tree.
  FieldNode od_root;
  size_t nfields = 0;
  bool on_demand = false;

  ~Filter() {
    for (auto &all : any) {
      for (auto &c : all) {
        for (auto &s : c.path) {
          Py_XDECREF(s.name);
        }
        for (auto &k : c.conds) {
          Py_XDECREF(k.v.py);
          for (auto &v : k.set) {
            Py_XDECREF(v.py);
          }
        }
      }
    }
  }
};

bool where_value(PyObject *o, WhereValue &v) {
  v.py = Py_NewRef(o);
  if (o == Py_None) {
    v.kind = WhereValue::null;
  } else if (PyBool_Check(o)) {
    v.kind = WhereValue::boolean;
    v.b = o == Py_True;
  } else if (PyLong_Check(o)) {
    PyObject *str = PyObject_Str(o);
    const char *ds = str == nullptr ? nullptr : PyUnicode_AsUTF8(str);
    if (ds == nullptr) {
      Py_XDECREF(str);
      return false;
    }
    v.digits = ds;
    Py_DECREF(str);
    int overflow;
    long long x = PyLong_AsLongLongAndOverflow(o, &overflow);
    if (x == -1 && PyErr_Occurred()) {
      return false;
    }
    if (overflow == 0) {
      v.kind = WhereValue::i64;
      v.i = x;
    } else {
      unsigned long long y = overflow > 0 ? PyLong_AsUnsignedLongLong(o) : 0;
      if (overflow > 0 && !(y == (unsigned long long)-1 && PyErr_Occurred())) {
        v.kind = WhereValue::u64;
        v.u = y;
      } else {
        // Beyond 64 bits: past every integer of the tape, and compared with
        // its doubles exactly (see round_sign).
        PyErr_Clear();
        v.kind = WhereValue::dbl;
        v.d = PyLong_AsDouble(o);
        if (v.d == -1.0 && PyErr_Occurred()) {
          PyErr_Clear(); // beyond the doubles
          v.d = overflow > 0 ? HUGE_VAL : -HUGE_VAL;
          v.round_sign = overflow > 0 ? 1 : -1;
        } else {
          PyObject *f = PyFloat_FromDouble(v.d);
          int gt = f == nullptr ? -1 : PyObject_RichCompareBool(f, o, Py_GT);
          int lt = gt < 0 ? -1 : PyObject_RichCompareBool(f, o, Py_LT);
          Py_XDECREF(f);
          if (lt < 0) {
            return false;
          }
          v.round_sign = gt ? 1 : lt ? -1 : 0;
        }
      }
    }
  } else if (PyFloat_Check(o)) {
    v.kind = WhereValue::dbl;
    v.d = PyFloat_AS_DOUBLE(o);
    if (std::isfinite(v.d) && std::trunc(v.d) == v.d) {
      // Its exact digits, for the bigints of the tape (another float is
      // never equal to one, nor between two).
      PyObject *n = PyLong_FromDouble(v.d);
      PyObject *str = n == nullptr ? nullptr : PyObject_Str(n);
      Py_XDECREF(n);
      const char *ds = str == nullptr ? nullptr : PyUnicode_AsUTF8(str);
      if (ds == nullptr) {
        Py_XDECREF(str);
        return false;
      }
      v.digits = ds;
      Py_DECREF(str);
    }
  } else if (PyUnicode_Check(o)) {
    Py_ssize_t n;
    const char *p = PyUnicode_AsUTF8AndSize(o, &n);
    if (p == nullptr) {
      return false;
    }
    v.kind = WhereValue::str;
    v.s.assign(p, size_t(n));
  } else {
    PyErr_Format(PyExc_TypeError,
                 "where operands must be None, bool, int, float or str, not %.200s",
                 Py_TYPE(o)->tp_name);
    return false;
  }
  return true;
}

bool where_cond(PyObject *o, WhereCond &c) {
  if (!PyTuple_Check(o)) {
    c.op = WhereCond::eq;
    return where_value(o, c.v);
  }
  if (PyTuple_GET_SIZE(o) != 2 || !PyUnicode_Check(PyTuple_GET_ITEM(o, 0))) {
    PyErr_SetString(PyExc_TypeError, "a where condition must be (operator, operand)");
    return false;
  }
  static const std::pair<const char *, WhereCond::Op> ops[] = {
      {"==", WhereCond::eq},     {"!=", WhereCond::ne},         {"<", WhereCond::lt},
      {"<=", WhereCond::le},     {">", WhereCond::gt},          {">=", WhereCond::ge},
      {"in", WhereCond::in},     {"not in", WhereCond::not_in}, {"exists", WhereCond::exists},
      {"startswith", WhereCond::startswith}};
  const char *name = PyUnicode_AsUTF8(PyTuple_GET_ITEM(o, 0));
  if (name == nullptr) {
    return false;
  }
  bool found = false;
  for (auto &[n, op] : ops) {
    if (strcmp(n, name) == 0) {
      c.op = op;
      found = true;
    }
  }
  if (!found) {
    PyErr_Format(PyExc_ValueError, "unknown where operator %R", PyTuple_GET_ITEM(o, 0));
    return false;
  }
  PyObject *arg = PyTuple_GET_ITEM(o, 1);
  if (c.op == WhereCond::in || c.op == WhereCond::not_in) {
    if (PyUnicode_Check(arg) || PyBytes_Check(arg) || PyDict_Check(arg)) {
      PyErr_SetString(PyExc_TypeError, "the operand of 'in' must be a list, tuple or set");
      return false;
    }
    PyObject *seq = PySequence_Fast(arg, "the operand of 'in' must be a list, tuple or set");
    if (seq == nullptr) {
      return false;
    }
    Py_ssize_t n = PySequence_Fast_GET_SIZE(seq);
    c.set.resize(size_t(n));
    for (Py_ssize_t k = 0; k < n; k++) {
      if (!where_value(PySequence_Fast_GET_ITEM(seq, k), c.set[size_t(k)])) {
        Py_DECREF(seq);
        return false;
      }
    }
    Py_DECREF(seq);
    return true;
  }
  if (c.op == WhereCond::exists && !PyBool_Check(arg)) {
    PyErr_SetString(PyExc_TypeError, "the operand of 'exists' must be True or False");
    return false;
  }
  if (c.op == WhereCond::startswith && !PyUnicode_Check(arg)) {
    PyErr_SetString(PyExc_TypeError, "the operand of 'startswith' must be a str");
    return false;
  }
  return where_value(arg, c.v);
}

bool where_all_dict(PyObject *dict, std::vector<WhereClause> &all);

// all: the clauses of the mapping m (a dict, or another mapping).
bool where_all(PyObject *m, std::vector<WhereClause> &all) {
  if (PyDict_Check(m)) {
    return where_all_dict(m, all);
  }
  int has_keys = 0;
  if (!PyUnicode_Check(m) && !PyList_Check(m) && !PyTuple_Check(m)) {
    PyObject *keys = PyObject_GetAttrString(m, "keys");
    has_keys = keys != nullptr ? 1 : PyErr_ExceptionMatches(PyExc_AttributeError) ? 0 : -1;
    if (has_keys == 0) {
      PyErr_Clear();
    }
    Py_XDECREF(keys);
  }
  if (has_keys <= 0) {
    if (has_keys == 0) {
      PyErr_Format(PyExc_TypeError,
                   "where must be a mapping of JSON pointers to conditions, or a list of "
                   "them, not %.200s",
                   Py_TYPE(m)->tp_name);
    }
    return false;
  }
  PyObject *dict = PyDict_New();
  if (dict == nullptr || PyDict_Update(dict, m) < 0) {
    Py_XDECREF(dict);
    return false;
  }
  bool ok = where_all_dict(dict, all);
  Py_DECREF(dict);
  return ok;
}

bool where_all_dict(PyObject *dict, std::vector<WhereClause> &all) {
  Py_ssize_t pos = 0;
  PyObject *key, *val;
  while (PyDict_Next(dict, &pos, &key, &val)) {
    all.emplace_back();
    WhereClause &c = all.back();
    if (!compile_pointer(key, c.path)) {
      return false;
    }
    if (PyList_Check(val)) {
      Py_ssize_t n = PyList_GET_SIZE(val);
      if (n == 0) {
        PyErr_SetString(PyExc_ValueError, "an empty list of where conditions");
        return false;
      }
      c.conds.resize(size_t(n));
      for (Py_ssize_t k = 0; k < n; k++) {
        PyObject *item = PyList_GET_ITEM(val, k);
        if (!PyTuple_Check(item)) {
          PyErr_SetString(PyExc_TypeError,
                          "a list of where conditions holds (operator, operand) tuples");
          return false;
        }
        if (!where_cond(item, c.conds[size_t(k)])) {
          return false;
        }
      }
    } else {
      c.conds.resize(1);
      if (!where_cond(val, c.conds[0])) {
        return false;
      }
    }
  }
  return true;
}

// The filter of `spec`, or nullptr with an exception.
Filter *compile_where(PyObject *spec) {
  Filter *f = new (std::nothrow) Filter();
  if (f == nullptr) {
    PyErr_NoMemory();
    return nullptr;
  }
  bool ok = true;
  if (PyList_Check(spec) || PyTuple_Check(spec)) {
    PyObject *seq = PySequence_Tuple(spec);
    ok = seq != nullptr;
    for (Py_ssize_t n = 0; ok && n < PyTuple_GET_SIZE(seq); n++) {
      f->any.emplace_back();
      ok = where_all(PyTuple_GET_ITEM(seq, n), f->any.back());
    }
    Py_XDECREF(seq);
  } else {
    f->any.emplace_back();
    ok = where_all(spec, f->any.back());
  }
  if (!ok) {
    delete f;
    return nullptr;
  }
  for (const auto &all : f->any) {
    for (const WhereClause &c : all) {
      f->clauses.push_back(&c);
    }
  }
  return f;
}

// The tree of the On-Demand walk, for the fields (or none) and the clauses.
void where_on_demand(Filter *f, const Fields *fields) {
  f->nfields = fields != nullptr ? fields->paths.size() : 0;
  for (size_t k = 0; k < f->nfields; k++) {
    tree_add(f->od_root, fields->paths[k], k);
  }
  for (size_t k = 0; k < f->clauses.size(); k++) {
    tree_add(f->od_root, f->clauses[k]->path, f->nfields + k);
  }
  f->on_demand = tree_on_demand(f->od_root);
}

// -1, 0 or 1 as a < b, a == b or a > b; 2 if unordered (NaN).
int cmp_i_d(int64_t a, double b) {
  if (std::isnan(b)) {
    return 2;
  }
  if (b >= 9223372036854775808.0) {
    return -1;
  }
  if (b < -9223372036854775808.0) {
    return 1;
  }
  double t = std::trunc(b);
  int64_t ti = int64_t(t);
  if (a != ti) {
    return a < ti ? -1 : 1;
  }
  return b > t ? -1 : b < t ? 1 : 0;
}

int cmp_u_d(uint64_t a, double b) {
  if (std::isnan(b)) {
    return 2;
  }
  if (b < 0) {
    return 1;
  }
  if (b >= 18446744073709551616.0) {
    return -1;
  }
  double t = std::trunc(b);
  uint64_t tu = uint64_t(t);
  if (a != tu) {
    return a < tu ? -1 : 1;
  }
  return b > t ? -1 : b < t ? 1 : 0;
}

int cmp_d_d(double a, double b) {
  return a < b ? -1 : a > b ? 1 : a == b ? 0 : 2;
}

int cmp_i_u(int64_t a, uint64_t b) {
  return a < 0 || uint64_t(a) < b ? -1 : uint64_t(a) > b ? 1 : 0;
}

// A value of a document, as the conditions read it: from the tape, or from
// On-Demand.
struct WhereRead {
  // n: null, b: bool, l: int64, u: uint64, d: double, s: string, Z: an
  // integer beyond 64 bits (its digits in s), c: an object or an array
  char k = 'c';
  bool b = false;
  int64_t i = 0;
  uint64_t u = 0;
  double d = 0;
  const char *s = nullptr;
  size_t len = 0;
};

// The value at tape index i.
WhereRead read_tape(const uint64_t *tape, const uint8_t *strings, size_t i) {
  WhereRead x;
  uint8_t type = uint8_t(tape[i] >> 56);
  switch (type) {
  case 'n':
    x.k = 'n';
    break;
  case 't':
  case 'f':
    x.k = 'b';
    x.b = type == 't';
    break;
  case 'l':
    x.k = 'l';
    memcpy(&x.i, &tape[i + 1], 8);
    break;
  case 'u':
    x.k = 'u';
    x.u = tape[i + 1];
    break;
  case 'd':
    x.k = 'd';
    memcpy(&x.d, &tape[i + 1], 8);
    break;
  case '"':
  case 'Z': {
    x.k = type == '"' ? 's' : 'Z';
    size_t idx = size_t(tape[i] & simdjson::internal::JSON_VALUE_MASK);
    uint32_t l;
    memcpy(&l, strings + idx, sizeof(l));
    x.s = reinterpret_cast<const char *>(strings + idx + sizeof(uint32_t));
    x.len = l;
    break;
  }
  default:
    x.k = 'c';
  }
  return x;
}

// Compares two integers written in decimal (an optional '-', then digits
// without leading zeros).
int cmp_decimal(const char *a, size_t al, const char *b, size_t bl) {
  bool na = al > 0 && a[0] == '-', nb = bl > 0 && b[0] == '-';
  if (na != nb) {
    return na ? -1 : 1;
  }
  a += na, al -= na, b += nb, bl -= nb;
  int r = al != bl ? (al < bl ? -1 : 1) : memcmp(a, b, al);
  r = r < 0 ? -1 : r > 0 ? 1 : 0;
  return na ? -r : r;
}

// Compares the number x with the operand v (a number): -1, 0, 1, or 2 if
// unordered.
int cmp_number(const WhereRead &x, const WhereValue &v) {
  if (x.k == 'Z') {
    if (!v.digits.empty()) { // an int, or a float with an integer value: exactly
      return cmp_decimal(x.s, x.len, v.digits.data(), v.digits.size());
    }
    // Another float: NaN, an infinity, or one with a fraction, so smaller
    // than 2^53 in magnitude, while x is at least 2^63. (As a double, an
    // integer of 309 digits or more would be infinite, and equal to inf.)
    if (std::isnan(v.d)) {
      return 2;
    }
    if (std::isinf(v.d)) {
      return v.d > 0 ? -1 : 1;
    }
    return x.len > 0 && x.s[0] == '-' ? -1 : 1;
  }
  int r;
  if (x.k == 'l') {
    r = v.kind == WhereValue::i64   ? (x.i < v.i ? -1 : x.i > v.i ? 1 : 0)
        : v.kind == WhereValue::u64 ? cmp_i_u(x.i, v.u)
                                    : cmp_i_d(x.i, v.d);
  } else if (x.k == 'u') {
    r = v.kind == WhereValue::i64   ? -cmp_i_u(v.i, x.u)
        : v.kind == WhereValue::u64 ? (x.u < v.u ? -1 : x.u > v.u ? 1 : 0)
                                    : cmp_u_d(x.u, v.d);
  } else {
    int s = v.kind == WhereValue::i64   ? cmp_i_d(v.i, x.d)
            : v.kind == WhereValue::u64 ? cmp_u_d(v.u, x.d)
                                        : 3;
    r = s == 3 ? cmp_d_d(x.d, v.d) : s == 2 ? 2 : -s;
  }
  // An int beyond 64 bits that rounded to this double.
  return r == 0 && v.kind == WhereValue::dbl ? v.round_sign : r;
}

// The value x against v: -1, 0, 1, or 2 when they do not compare
// (different kinds, NaN, or a container).
int cmp_read(const WhereRead &x, const WhereValue &v) {
  switch (x.k) {
  case 'n':
    return v.kind == WhereValue::null ? 0 : 2;
  case 'b':
    if (v.kind != WhereValue::boolean) {
      return 2;
    }
    return x.b == v.b ? 0 : x.b ? 1 : -1;
  case 'l':
  case 'u':
  case 'd':
  case 'Z':
    if (v.kind != WhereValue::i64 && v.kind != WhereValue::u64 && v.kind != WhereValue::dbl) {
      return 2;
    }
    return cmp_number(x, v);
  case 's': {
    if (v.kind != WhereValue::str) {
      return 2;
    }
    // UTF-8 bytes order strings by code point, as Python does.
    int r = memcmp(x.s, v.s.data(), std::min(x.len, v.s.size()));
    if (r != 0) {
      return r < 0 ? -1 : 1;
    }
    return x.len < v.s.size() ? -1 : x.len > v.s.size() ? 1 : 0;
  }
  default:
    return 2;
  }
}

// Whether the condition holds for r, the result of the comparison (see
// cmp_read) of the value with the operand.
inline bool holds(WhereCond::Op op, int r) {
  switch (op) {
  case WhereCond::eq:
    return r == 0;
  case WhereCond::ne:
    return r != 0;
  case WhereCond::lt:
    return r == -1;
  case WhereCond::le:
    return r == -1 || r == 0;
  case WhereCond::gt:
    return r == 1;
  case WhereCond::ge:
    return r == 1 || r == 0;
  default:
    return false;
  }
}

// Whether the condition holds for x (nullptr: missing).
bool cond_holds(const WhereRead *x, const WhereCond &c) {
  if (x == nullptr) {
    return c.op == WhereCond::exists && !c.v.b;
  }
  switch (c.op) {
  case WhereCond::exists:
    return c.v.b;
  case WhereCond::in:
  case WhereCond::not_in: {
    bool found = false;
    for (const WhereValue &v : c.set) {
      if (cmp_read(*x, v) == 0) {
        found = true;
        break;
      }
    }
    return found == (c.op == WhereCond::in);
  }
  case WhereCond::startswith:
    return x->k == 's' && x->len >= c.v.s.size() && memcmp(x->s, c.v.s.data(), c.v.s.size()) == 0;
  default:
    return holds(c.op, cmp_read(*x, c.v));
  }
}

// Whether all the conditions of the clause hold for x (nullptr: missing).
bool clause_holds(const WhereRead *x, const WhereClause &c) {
  for (const WhereCond &k : c.conds) {
    if (!cond_holds(x, k)) {
      return false;
    }
  }
  return true;
}

// Tape index of the value at path from the root (index 1), or 0.
size_t tape_at(const uint64_t *tape, const uint8_t *strings, const std::vector<FieldStep> &path) {
  size_t i = 1;
  for (const FieldStep &s : path) {
    uint8_t type = uint8_t(tape[i] >> 56);
    if (type == '{') {
      i = find_key_in(tape, strings, i, s.key.data(), s.key.size());
    } else if (type == '[' && s.index != SIZE_MAX) {
      i = walk_to(tape, i + 1, 0, s.index, close_of(tape, i));
    } else {
      i = 0;
    }
    if (i == 0) {
      break;
    }
  }
  return i;
}

// Whether the document on the tape satisfies the filter. No Python object
// is made: callable on a detached thread.
bool where_match(const document &doc, const Filter &f) {
  const uint64_t *tape = doc.tape.get();
  const uint8_t *strings = doc.string_buf.get();
  for (const auto &all : f.any) {
    bool ok = true;
    for (const WhereClause &c : all) {
      size_t i = tape_at(tape, strings, c.path);
      WhereRead x;
      if (i != 0) {
        x = read_tape(tape, strings, i);
      }
      if (!clause_holds(i != 0 ? &x : nullptr, c)) {
        ok = false;
        break;
      }
    }
    if (ok) {
      return true;
    }
  }
  return false;
}

// The kind (as WhereValue::Kind, numbers as dbl) of a json-decoded value,
// or -1 for a container.
int py_kind(PyObject *o) {
  if (o == Py_None) {
    return WhereValue::null;
  }
  if (PyBool_Check(o)) {
    return WhereValue::boolean;
  }
  if (PyLong_Check(o) || PyFloat_Check(o)) {
    return WhereValue::dbl;
  }
  if (PyUnicode_Check(o)) {
    return WhereValue::str;
  }
  return -1;
}

// As cmp_tape, for a value that json decoded; -3 with an exception.
int cmp_py(PyObject *o, const WhereValue &v) {
  int k = py_kind(o);
  int vk = v.kind == WhereValue::i64 || v.kind == WhereValue::u64 ? int(WhereValue::dbl)
                                                                  : int(v.kind);
  if (k < 0 || k != vk) {
    return 2;
  }
  if (k == WhereValue::null) {
    return 0;
  }
  int lt = PyObject_RichCompareBool(o, v.py, Py_LT);
  int gt = lt < 0 ? -1 : PyObject_RichCompareBool(o, v.py, Py_GT);
  int eq = gt < 0 ? -1 : PyObject_RichCompareBool(o, v.py, Py_EQ);
  if (eq < 0) {
    return -3;
  }
  return lt ? -1 : gt ? 1 : eq ? 0 : 2;
}

// 1 if the condition holds for o (nullptr: missing), 0 if not, -1 with an
// exception.
int cond_on_py(PyObject *o, const WhereCond &c) {
  if (o == nullptr) {
    return c.op == WhereCond::exists && !c.v.b;
  }
  switch (c.op) {
  case WhereCond::exists:
    return c.v.b;
  case WhereCond::in:
  case WhereCond::not_in: {
    bool found = false;
    for (const WhereValue &v : c.set) {
      int r = cmp_py(o, v);
      if (r == -3) {
        return -1;
      }
      if (r == 0) {
        found = true;
        break;
      }
    }
    return found == (c.op == WhereCond::in);
  }
  case WhereCond::startswith: {
    if (!PyUnicode_Check(o)) {
      return 0;
    }
    Py_ssize_t r = PyUnicode_Tailmatch(o, c.v.py, 0, PY_SSIZE_T_MAX, -1);
    return r < 0 ? -1 : int(r);
  }
  default: {
    int r = cmp_py(o, c.v);
    return r == -3 ? -1 : holds(c.op, r);
  }
  }
}

// Whether a document that json decoded satisfies the filter: 1, 0, or -1
// with an exception.
int where_match_py(PyObject *value, const Filter &f) {
  for (const auto &all : f.any) {
    bool ok = true;
    for (const WhereClause &c : all) {
      PyObject *v = value; // borrowed
      for (const FieldStep &s : c.path) {
        if (PyDict_Check(v)) {
          v = PyDict_GetItemWithError(v, s.name);
          if (v == nullptr && PyErr_Occurred()) {
            return -1;
          }
        } else if (PyList_Check(v) && s.index != SIZE_MAX &&
                   s.index < size_t(PyList_GET_SIZE(v))) {
          v = PyList_GET_ITEM(v, Py_ssize_t(s.index));
        } else {
          v = nullptr;
        }
        if (v == nullptr) {
          break;
        }
      }
      for (const WhereCond &k : c.conds) {
        int r = cond_on_py(v, k);
        if (r < 0) {
          return -1;
        }
        if (r == 0) {
          ok = false;
          break;
        }
      }
      if (!ok) {
        break;
      }
    }
    if (ok) {
      return 1;
    }
  }
  return 0;
}

// --- Document ---------------------------------------------------------------

void free_copy(document *d);

void document_dealloc(PyObject *self) {
  PyTypeObject *tp = Py_TYPE(self);
  DocumentObject *owner = reinterpret_cast<DocumentObject *>(self);
  if (owner->copied) {
    free_copy(owner->doc);
  } else {
    give_back(owner->doc);
  }
  PyObject_Free(self);
  Py_DECREF(tp);
}

PyType_Slot document_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void *>(document_dealloc)},
    {0, nullptr},
};

PyType_Spec document_spec = {
    "fastsimdjson._Document", sizeof(DocumentObject), 0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION, document_slots,
};

// --- Object and Array -------------------------------------------------------

inline ProxyObject *proxy(PyObject *self) {
  return reinterpret_cast<ProxyObject *>(self);
}

void proxy_dealloc(PyObject *self) {
  PyTypeObject *tp = Py_TYPE(self);
  Py_DECREF(proxy(self)->owner);
  PyObject_Free(self);
  Py_DECREF(tp);
}

Py_ssize_t proxy_length(PyObject *self) {
  return Py_ssize_t(count_of(tape_of(proxy(self)->owner), proxy(self)->start));
}

PyObject *proxy_at_pointer(PyObject *self, PyObject *arg) {
  return at_pointer(proxy(self)->owner, proxy(self)->start, arg);
}

PyObject *proxy_materialize(PyObject *self, PyObject *) {
  return build_with_gc_paused(*proxy(self)->owner->doc, proxy(self)->start);
}

PyObject *new_iter(PyObject *self, IterKind kind) {
  ProxyObject *p = proxy(self);
  IterObject *it = PyObject_New(IterObject, IterType);
  if (it == nullptr) {
    return nullptr;
  }
  Py_INCREF(p->owner);
  it->owner = p->owner;
  it->pos = p->start + 1;
  it->end = close_of(tape_of(p->owner), p->start);
  it->kind = kind;
  return reinterpret_cast<PyObject *>(it);
}

// Object

// Returns the tape index of the value, 0 if absent, or -1 (as size_t) with
// an exception set.
size_t object_lookup(PyObject *self, PyObject *key) {
  if (!PyUnicode_Check(key)) {
    return 0;
  }
  Py_ssize_t len;
  const char *s = PyUnicode_AsUTF8AndSize(key, &len);
  if (s == nullptr) {
    // Lone surrogates cannot be encoded, and cannot be keys of a document.
    if (!PyErr_ExceptionMatches(PyExc_UnicodeEncodeError)) {
      return size_t(-1);
    }
    PyErr_Clear();
    return 0;
  }
  return find_key(proxy(self)->owner, proxy(self)->start, s, size_t(len));
}

PyObject *object_subscript(PyObject *self, PyObject *key) {
  size_t v = object_lookup(self, key);
  if (v == size_t(-1)) {
    return nullptr;
  }
  if (v == 0) {
    PyErr_SetObject(PyExc_KeyError, key);
    return nullptr;
  }
  return value_at(proxy(self)->owner, v);
}

int object_contains(PyObject *self, PyObject *key) {
  size_t v = object_lookup(self, key);
  return v == size_t(-1) ? -1 : v != 0;
}

PyObject *object_get(PyObject *self, PyObject *const *args, Py_ssize_t nargs) {
  if (nargs < 1 || nargs > 2) {
    PyErr_SetString(PyExc_TypeError, "get expected 1 or 2 arguments");
    return nullptr;
  }
  size_t v = object_lookup(self, args[0]);
  if (v == size_t(-1)) {
    return nullptr;
  }
  if (v == 0) {
    PyObject *dflt = nargs == 2 ? args[1] : Py_None;
    Py_INCREF(dflt);
    return dflt;
  }
  return value_at(proxy(self)->owner, v);
}

PyObject *object_iter(PyObject *self) { return new_iter(self, ITER_KEYS); }
PyObject *object_keys(PyObject *self, PyObject *) { return new_iter(self, ITER_KEYS); }
PyObject *object_values(PyObject *self, PyObject *) { return new_iter(self, ITER_VALUES); }
PyObject *object_items(PyObject *self, PyObject *) { return new_iter(self, ITER_ITEMS); }

PyObject *object_repr(PyObject *self) {
  return PyUnicode_FromFormat("<fastsimdjson.Object with %zd keys>", proxy_length(self));
}

PyMethodDef object_methods[] = {
    {"get", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(object_get)),
     METH_FASTCALL, "Value of key, or default (None) if there is no such key."},
    {"keys", object_keys, METH_NOARGS, "Iterator over the keys."},
    {"values", object_values, METH_NOARGS, "Iterator over the values."},
    {"items", object_items, METH_NOARGS, "Iterator over (key, value) pairs."},
    {"as_dict", proxy_materialize, METH_NOARGS,
     "Convert to a dict, recursively, like loads."},
    {"at_pointer", proxy_at_pointer, METH_O, "Value at a JSON Pointer (RFC 6901)."},
    {nullptr, nullptr, 0, nullptr},
};

PyType_Slot object_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void *>(proxy_dealloc)},
    {Py_tp_repr, reinterpret_cast<void *>(object_repr)},
    {Py_tp_iter, reinterpret_cast<void *>(object_iter)},
    {Py_tp_methods, object_methods},
    {Py_mp_length, reinterpret_cast<void *>(proxy_length)},
    {Py_mp_subscript, reinterpret_cast<void *>(object_subscript)},
    {Py_sq_contains, reinterpret_cast<void *>(object_contains)},
    {Py_tp_doc, const_cast<char *>(
        "Read-only view of a JSON object. Values are converted on access; "
        "nested objects and arrays are returned as views.")},
    {0, nullptr},
};

PyType_Spec object_spec = {
    "fastsimdjson.Object", sizeof(ProxyObject), 0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION | Py_TPFLAGS_MAPPING,
    object_slots,
};

// Array

PyObject *array_item(PyObject *self, Py_ssize_t k) {
  Py_ssize_t n = -1;
  if (k < 0) {
    n = proxy_length(self);
    k += n;
  }
  size_t i = k < 0 ? 0 : find_index(proxy(self), size_t(k));
  if (i == 0) {
    PyErr_SetString(PyExc_IndexError, "array index out of range");
    return nullptr;
  }
  return value_at(proxy(self)->owner, i);
}

PyObject *array_subscript(PyObject *self, PyObject *key) {
  if (PySlice_Check(key)) {
    Py_ssize_t start, stop, step;
    if (PySlice_Unpack(key, &start, &stop, &step) < 0) {
      return nullptr;
    }
    Py_ssize_t n = PySlice_AdjustIndices(proxy_length(self), &start, &stop, step);
    PyObject *list = PyList_New(n);
    if (list == nullptr) {
      return nullptr;
    }
    for (Py_ssize_t j = 0, k = start; j < n; j++, k += step) {
      PyObject *v = array_item(self, k);
      if (v == nullptr) {
        Py_DECREF(list);
        return nullptr;
      }
      PyList_SET_ITEM(list, j, v);
    }
    return list;
  }
  Py_ssize_t k = PyNumber_AsSsize_t(key, PyExc_IndexError);
  if (k == -1 && PyErr_Occurred()) {
    return nullptr;
  }
  return array_item(self, k);
}

PyObject *array_iter(PyObject *self) { return new_iter(self, ITER_ELEMENTS); }

PyObject *array_repr(PyObject *self) {
  return PyUnicode_FromFormat("<fastsimdjson.Array with %zd elements>", proxy_length(self));
}

PyMethodDef array_methods[] = {
    {"as_list", proxy_materialize, METH_NOARGS,
     "Convert to a list, recursively, like loads."},
    {"at_pointer", proxy_at_pointer, METH_O, "Value at a JSON Pointer (RFC 6901)."},
    {nullptr, nullptr, 0, nullptr},
};

PyType_Slot array_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void *>(proxy_dealloc)},
    {Py_tp_repr, reinterpret_cast<void *>(array_repr)},
    {Py_tp_iter, reinterpret_cast<void *>(array_iter)},
    {Py_tp_methods, array_methods},
    {Py_mp_length, reinterpret_cast<void *>(proxy_length)},
    {Py_mp_subscript, reinterpret_cast<void *>(array_subscript)},
    {Py_sq_length, reinterpret_cast<void *>(proxy_length)},
    {Py_sq_item, reinterpret_cast<void *>(array_item)},
    {Py_tp_doc, const_cast<char *>(
        "Read-only view of a JSON array. Elements are converted on access; "
        "nested objects and arrays are returned as views.")},
    {0, nullptr},
};

PyType_Spec array_spec = {
    "fastsimdjson.Array", sizeof(ProxyObject), 0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION | Py_TPFLAGS_SEQUENCE,
    array_slots,
};

// --- Iterator ---------------------------------------------------------------

void iter_dealloc(PyObject *self) {
  PyTypeObject *tp = Py_TYPE(self);
  Py_DECREF(reinterpret_cast<IterObject *>(self)->owner);
  PyObject_Free(self);
  Py_DECREF(tp);
}

PyObject *iter_next(PyObject *self) {
  IterObject *it = reinterpret_cast<IterObject *>(self);
  const uint64_t *tape = tape_of(it->owner);
  size_t pos;
  // A free-threaded build may share an iterator between threads: claim the
  // element and advance in one step.
  Py_BEGIN_CRITICAL_SECTION(self);
  pos = it->pos;
  if (pos < it->end) {
    it->pos = skip(tape, it->kind == ITER_ELEMENTS ? pos : pos + 1);
  }
  Py_END_CRITICAL_SECTION();
  if (pos >= it->end) {
    return nullptr;
  }
  switch (it->kind) {
  case ITER_ELEMENTS:
    return value_at(it->owner, pos);
  case ITER_VALUES:
    return value_at(it->owner, pos + 1);
  default:
    break;
  }
  size_t len;
  const char *s = Builder(*it->owner->doc).str_at(tape[pos], &len);
  PyObject *key = make_key(g_thread_parser.key_cache, s, len);
  if (key == nullptr || it->kind == ITER_KEYS) {
    return key;
  }
  PyObject *value = value_at(it->owner, pos + 1);
  if (value == nullptr) {
    Py_DECREF(key);
    return nullptr;
  }
  PyObject *pair = PyTuple_New(2);
  if (pair == nullptr) {
    Py_DECREF(key);
    Py_DECREF(value);
    return nullptr;
  }
  PyTuple_SET_ITEM(pair, 0, key);
  PyTuple_SET_ITEM(pair, 1, value);
  return pair;
}

PyType_Slot iter_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void *>(iter_dealloc)},
    {Py_tp_iter, reinterpret_cast<void *>(PyObject_SelfIter)},
    {Py_tp_iternext, reinterpret_cast<void *>(iter_next)},
    {0, nullptr},
};

PyType_Spec iter_spec = {
    "fastsimdjson._Iterator", sizeof(IterObject), 0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION, iter_slots,
};

// --- parse() ----------------------------------------------------------------

// The root of document d, which the returned view takes over (d is a copy
// from copy_document when `copied`).
PyObject *view_of(document *d, bool copied = false) {
  DocumentObject *owner = PyObject_New(DocumentObject, DocumentType);
  if (owner == nullptr) {
    if (copied) {
      free_copy(d);
    } else {
      give_back(d);
    }
    return nullptr;
  }
  owner->doc = d;
  owner->copied = copied;
  PyObject *root = value_at(owner, 1); // skip the root entry
  Py_DECREF(owner);
  return root;
}

PyObject *parse_lazy_buffer(const char *buf, size_t len, PyObject *original) {
  if (!ensure_parser()) {
    return nullptr;
  }
  document *d = g_thread_parser.spare;
  g_thread_parser.spare = nullptr;
  if (d == nullptr) {
    d = new (std::nothrow) document();
    if (d == nullptr) {
      return PyErr_NoMemory();
    }
  }
  simdjson::error_code err = parse_into(*d, buf, len);
  release_large_parser();
  if (err) {
    give_back(d);
    return fallback_loads(original);
  }
  return view_of(d);
}

PyObject *parse(PyObject *, PyObject *arg) {
  return with_input<parse_lazy_buffer>(arg);
}

// ---------------------------------------------------------------------------
// dumps: Python objects to JSON text, with the output of json.dumps. The
// encoder handles the usual types and options; anything else (a cls
// argument, skipkeys, a circular reference, NaN with allow_nan=False, a key
// or an object it cannot encode) is handed to json.dumps, which produces the
// result or raises the same exception that json would raise.
// ---------------------------------------------------------------------------
enum EncodeStatus { ENCODE_OK = 0, ENCODE_ERROR = -1, ENCODE_FALLBACK = 1 };

// A new reference to item i of a list, or nullptr past its end: the list may
// shrink while we encode it (default may change it, or another thread).
inline PyObject *list_item(PyObject *list, Py_ssize_t i) {
  if (i >= PyList_GET_SIZE(list)) {
    return nullptr; // checked first: an IndexError per list would be costly
  }
#ifdef Py_GIL_DISABLED
  PyObject *item = PyList_GetItemRef(list, i); // another thread may change it
  if (item == nullptr) {
    PyErr_Clear();
  }
  return item;
#else
  return Py_NewRef(PyList_GET_ITEM(list, i));
#endif
}

const char HEX_DIGITS[] = "0123456789abcdef";

// Growable output buffer. Callers reserve the worst case for a value, then
// write without checks. Allocation failure throws std::bad_alloc, caught in
// dumps (no Python frame is unwound: the encoder only throws from its
// own frames).
struct OutBuf {
  char *buf = nullptr;
  size_t len = 0;
  size_t cap = 0;
  // With as_bytes, the output is written into a bytes object (no final copy).
  bool as_bytes = false;
  PyObject *bytes = nullptr;
  explicit OutBuf(bool b = false) : as_bytes(b) {}
  OutBuf(const OutBuf &) = delete;
  OutBuf &operator=(const OutBuf &) = delete;
  // A buffer up to this size goes to the thread's spare when it is freed.
  static constexpr size_t SPARE_MAX = size_t(4) << 20;
  ~OutBuf() {
    if (as_bytes) {
      Py_XDECREF(bytes);
    } else if (buf != nullptr) {
      ThreadParser &t = g_thread_parser;
      if (cap <= SPARE_MAX && cap > t.spare_out_cap) {
        free(t.spare_out);
        t.spare_out = buf;
        t.spare_out_cap = cap;
      } else {
        free(buf);
      }
    }
  }
  FSJ_NOINLINE void grow(size_t n) {
    if (!as_bytes && buf == nullptr && g_thread_parser.spare_out != nullptr) {
      // Take the thread's spare (another OutBuf of the thread, as in a
      // nested dumps, starts without it).
      ThreadParser &t = g_thread_parser;
      buf = t.spare_out;
      cap = t.spare_out_cap;
      t.spare_out = nullptr;
      t.spare_out_cap = 0;
      if (len + n + 1 <= cap) {
        return;
      }
    }
    // As orjson: a bytes object of one page, doubled as needed (the sizes
    // matter to glibc, which may move a large buffer at each growth).
    size_t c = cap == 0 ? 4096 - sizeof(PyBytesObject) : cap;
    while (c < len + n + 1) {
      c *= 2;
    }
    if (as_bytes) {
      if (bytes == nullptr) {
        bytes = PyBytes_FromStringAndSize(nullptr, Py_ssize_t(c));
      } else if (_PyBytes_Resize(&bytes, Py_ssize_t(c)) < 0) {
        bytes = nullptr;
      }
      if (bytes == nullptr) {
        throw std::bad_alloc();
      }
      buf = PyBytes_AS_STRING(bytes);
    } else {
      char *p = static_cast<char *>(realloc(buf, c));
      if (p == nullptr) {
        throw std::bad_alloc();
      }
      buf = p;
    }
    cap = c;
  }
  // The bytes written (as_bytes only); the buffer gives it up.
  PyObject *take_bytes() {
    if (bytes == nullptr) {
      return PyBytes_FromStringAndSize(nullptr, 0);
    }
    if (len >= cap / 2) {
      // At least half full: keep the allocation, as orjson does. Shrinking a
      // large buffer lowers glibc's threshold for mmap, and the next large
      // output then moves to fresh pages at each growth.
      Py_SET_SIZE(bytes, Py_ssize_t(len));
      buf[len] = '\0';
    } else if (_PyBytes_Resize(&bytes, Py_ssize_t(len)) < 0) {
      bytes = nullptr;
      return nullptr;
    }
    PyObject *r = bytes;
    bytes = nullptr;
    return r;
  }
  // Pointer to the end of the output, with room for n more bytes.
  inline char *reserve(size_t n) {
    if (len + n > cap) {
      grow(n);
    }
    return buf + len;
  }
  inline void push_back(char c) {
    *reserve(1) = c;
    len++;
  }
  inline void append(const char *s, size_t n) {
    memcpy(reserve(n), s, n);
    len += n;
  }
  inline void append(const char *s) { append(s, strlen(s)); }
  inline void append(const std::string &s) { append(s.data(), s.size()); }
  inline void append(size_t n, char c) {
    memset(reserve(n), c, n);
    len += n;
  }
  size_t size() const { return len; }
  const char *data() const { return buf; }
};

// The 8 decimal digits of v < 10^8 as ASCII, most significant first in
// memory, computed in parallel within a 64-bit word.
inline uint64_t eight_digits(uint32_t v) {
  uint64_t merged = uint64_t(v / 10000) | (uint64_t(v % 10000) << 32);
  uint64_t hundreds = ((merged * 10486) >> 20) & 0x0000007F0000007FULL;
  uint64_t pairs = hundreds | ((merged - hundreds * 100) << 16);
  uint64_t tens = ((pairs * 103) >> 10) & 0x000F000F000F000FULL;
  uint64_t digits = tens | ((pairs - tens * 10) << 8);
  return digits + 0x3030303030303030ULL;
}

// Number of decimal digits of v > 0.
inline int decimal_digits(uint64_t v) {
  static const uint64_t powers[] = {
      1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL,
      100000000ULL, 1000000000ULL, 10000000000ULL, 100000000000ULL, 1000000000000ULL,
      10000000000000ULL, 100000000000000ULL, 1000000000000000ULL,
      10000000000000000ULL, 100000000000000000ULL, 1000000000000000000ULL,
      10000000000000000000ULL};
  int bits = 64 - clz64(v | 1);
  int guess = (bits * 1233) >> 12; // log10(2) ~ 1233 / 4096
  return guess + (v >= powers[guess]);
}

// A finite double as Python's repr writes it, or as orjson does. dragonbox
// gives the shortest digits that round-trip, the same digits as repr
// (checked on millions of values). repr writes them in fixed notation when
// the decimal exponent is in (-4, 16], and as d.ddde+XX otherwise (at least
// two exponent digits); orjson uses fixed notation from one more decade
// down, (-5, 16], and does not pad the exponent (1e-6).
// Stores 24 bytes at dst: the digit field w (3 words of ASCII digits, then
// filler) starting at its byte s, shifted in registers. The digits are never
// read back from memory: a load spanning several recent stores would stall.
inline void store_digits(char *dst, const uint64_t *w, unsigned s) {
  unsigned q = s >> 3, r = (s & 7) * 8;
  uint64_t a0 = w[q], a1 = w[q + 1], a2 = w[q + 2], a3 = w[q + 3];
  uint64_t o0 = r ? (a0 >> r) | (a1 << (64 - r)) : a0;
  uint64_t o1 = r ? (a1 >> r) | (a2 << (64 - r)) : a1;
  uint64_t o2 = r ? (a2 >> r) | (a3 << (64 - r)) : a2;
  memcpy(dst, &o0, 8);
  memcpy(dst + 8, &o1, 8);
  memcpy(dst + 16, &o2, 8);
}

template <bool Orjson>
FSJ_NOINLINE void append_float_layout(OutBuf &out, double v) {
  char *p = out.reserve(64); // writes overshoot the result: reserve the room
  char *start = p;
  if (std::signbit(v)) {
    *p++ = '-';
    v = -v;
  }
  if (v == 0) {
    memcpy(p, "0.0", 3);
    out.len += size_t(p + 3 - start);
    return;
  }
  // The shortest digits that round-trip (zmij: the digits of repr, possibly
  // followed by zeros), as a field of 24 ASCII digits in three words. The
  // first significant digit is at byte z; trailing '0's are dropped by
  // counting them in the words, not by dividing.
  zmij::dec_fp<> dec = zmij::to_decimal(v);
  uint64_t sig = dec.sig;
  const uint64_t zeros = 0x3030303030303030ULL;
  const uint64_t w[7] = {eight_digits(uint32_t(sig / 10000000000000000ULL)),
                         eight_digits(uint32_t((sig / 100000000) % 100000000)),
                         eight_digits(uint32_t(sig % 100000000)), zeros, zeros, zeros, zeros};
  int nd = decimal_digits(sig);
  // Trailing '0' digits: the last digit is the most significant byte of w[2].
  int tz;
  if (uint64_t x = w[2] ^ zeros) {
    tz = clz64(x) / 8;
  } else if (uint64_t y = w[1] ^ zeros) {
    tz = 8 + clz64(y) / 8;
  } else {
    tz = 16 + clz64(w[0] ^ zeros) / 8;
  }
  unsigned z = unsigned(24 - nd);
  int decpt = nd + dec.exp; // v = 0.d * 10^decpt
  nd -= tz;
  if (decpt > (Orjson ? -5 : -4) && decpt <= 16) {
    if (decpt <= 0) {
      memcpy(p, "0.000000", 8); // "0." and up to four zeros
      p += 2 - decpt;
      store_digits(p, w, z);
      p += nd;
    } else if (decpt >= nd) {
      store_digits(p, w, z); // the digits, then zeros from the filler
      p += decpt;
      memcpy(p, ".0", 2);
      p += 2;
    } else {
      store_digits(p, w, z);
      p += decpt;
      *p++ = '.';
      store_digits(p, w, z + unsigned(decpt));
      p += nd - decpt;
    }
  } else {
    // d.ddd: the digits one byte further, then the first moved before '.'.
    store_digits(p + 1, w, z);
    p[0] = p[1];
    if (nd > 1) {
      p[1] = '.';
      p += nd + 1;
    } else {
      p += 1;
    }
    int e = decpt - 1;
    *p++ = 'e';
    *p++ = e < 0 ? '-' : '+';
    if (e < 0) {
      e = -e;
    }
    if (e >= 100) {
      *p++ = char('0' + e / 100);
    }
    if (e >= 10 || !Orjson) {
      *p++ = char('0' + (e / 10) % 10);
    }
    *p++ = char('0' + e % 10);
  }
  out.len += size_t(p - start);
}

// zmij writes the digits of repr: fixed notation for 1e-4 <= |v| < 1e16,
// d.ddde+XX otherwise. Integral values lack repr's ".0"; orjson also writes
// 1e-5 <= |v| < 1e-4 in fixed notation (append_float_layout) and does not pad
// a negative exponent (1e-6, not 1e-06). The bounds are compared as doubles:
// the shortest digits of a double below 1e-5 (or 1e-4) are below it too.
template <bool Orjson>
inline void append_float(OutBuf &out, double v) {
  double a = std::fabs(v);
  if (Orjson && a >= 1e-5 && a < 1e-4) {
    append_float_layout<true>(out, v);
    return;
  }
  char *p = out.reserve(64); // zmij needs 34 bytes, ".0" 2 more
  char *e = zmij::detail::write(p, v);
  if (a < 1e16 && a == double(int64_t(a))) {
    memcpy(e, ".0", 2);
    e += 2;
  } else if (Orjson && e - p >= 4 && e[-4] == 'e' && e[-3] == '-' && e[-2] == '0') {
    e[-2] = e[-1];
    e--;
  }
  out.len += size_t(e - p);
}

const char DIGIT_PAIRS[] =
    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

// Decimal digits by magnitude, from pairs of digits (as itoap, which orjson
// uses): v < 10^4 in one to four digits, wider values in chunks of exactly
// four or eight digits.
inline char *write_u32_small(char *p, uint32_t v) { // v < 10^4
  if (v < 100) {
    if (v < 10) {
      *p = char('0' + v);
      return p + 1;
    }
    memcpy(p, DIGIT_PAIRS + 2 * v, 2);
    return p + 2;
  }
  uint32_t hi = v / 100, lo = v % 100;
  if (v < 1000) {
    *p = char('0' + hi);
    memcpy(p + 1, DIGIT_PAIRS + 2 * lo, 2);
    return p + 3;
  }
  memcpy(p, DIGIT_PAIRS + 2 * hi, 2);
  memcpy(p + 2, DIGIT_PAIRS + 2 * lo, 2);
  return p + 4;
}

inline char *write_u32_eight(char *p, uint32_t v) { // v < 10^8
  if (v < 10000) {
    return write_u32_small(p, v);
  }
  p = write_u32_small(p, v / 10000);
  uint32_t lo = v % 10000;
  memcpy(p, DIGIT_PAIRS + 2 * (lo / 100), 2);
  memcpy(p + 2, DIGIT_PAIRS + 2 * (lo % 100), 2);
  return p + 4;
}

inline char *write_u64(char *p, uint64_t v) {
  if (v < 100000000) {
    return write_u32_eight(p, uint32_t(v));
  }
  uint64_t low;
  if (v < 10000000000000000ULL) {
    p = write_u32_eight(p, uint32_t(v / 100000000));
  } else {
    uint64_t hi = v / 100000000;
    p = write_u32_small(p, uint32_t(hi / 100000000)); // at most 1844
    low = eight_digits(uint32_t(hi % 100000000));
    memcpy(p, &low, 8);
    p += 8;
  }
  low = eight_digits(uint32_t(v % 100000000));
  memcpy(p, &low, 8);
  return p + 8;
}

inline void append_u64(OutBuf &out, uint64_t v) {
  char *p = out.reserve(20);
  out.len += size_t(write_u64(p, v) - p);
}

inline void append_i64(OutBuf &out, long long v) {
  char *p = out.reserve(21);
  char *q = p;
  *q = '-';
  q += v < 0;
  uint64_t u = v < 0 ? uint64_t(0) - uint64_t(v) : uint64_t(v);
  out.len += size_t(write_u64(q, u) - p);
}

// Writes the JSON escape of c at p (at most 12 bytes); returns the new end.
inline char *write_escaped(char *p, uint32_t c) {
  char short_form = 0;
  switch (c) {
  case '"': short_form = '"'; break;
  case '\\': short_form = '\\'; break;
  case '\b': short_form = 'b'; break;
  case '\f': short_form = 'f'; break;
  case '\n': short_form = 'n'; break;
  case '\r': short_form = 'r'; break;
  case '\t': short_form = 't'; break;
  default: break;
  }
  if (short_form != 0) {
    p[0] = '\\';
    p[1] = short_form;
    return p + 2;
  }
  if (c >= 0x10000) {
    c -= 0x10000;
    p = write_escaped(p, 0xD800 | (c >> 10));
    return write_escaped(p, 0xDC00 | (c & 0x3FF));
  }
  p[0] = '\\';
  p[1] = 'u';
  p[2] = HEX_DIGITS[(c >> 12) & 0xF];
  p[3] = HEX_DIGITS[(c >> 8) & 0xF];
  p[4] = HEX_DIGITS[(c >> 4) & 0xF];
  p[5] = HEX_DIGITS[c & 0xF];
  return p + 6;
}

// The ASCII characters that need an escape: control characters, '"', '\',
// and DEL when escape_del (json with ensure_ascii escapes all but ' '..'~').
inline bool byte_needs_escape(uint8_t c, bool escape_del) {
  return c < 0x20 || c == '"' || c == '\\' || (c == 0x7F && escape_del);
}

// The high bit of each byte of w that may need an escape: exact up to the
// first that does (a borrow may mark the bytes above it); bytes >= 0x80
// never do.
inline uint64_t escape_bits(uint64_t w, bool escape_del) {
  const uint64_t ones = 0x0101010101010101ULL;
  const uint64_t highs = 0x8080808080808080ULL;
  uint64_t lt20 = (w - ones * 0x20) & ~w;
  uint64_t q = w ^ (ones * '"');
  uint64_t b = w ^ (ones * '\\');
  uint64_t eq = ((q - ones) & ~q) | ((b - ones) & ~b);
  if (escape_del) {
    uint64_t d = w ^ (ones * 0x7F);
    eq |= (d - ones) & ~d;
  }
  return (lt20 | eq) & highs;
}

// True when one of the 8 bytes in w may need an escape (exact when none
// does).
inline bool word_needs_escape(uint64_t w, bool escape_del) {
  return escape_bits(w, escape_del) != 0;
}

// Bit mask of the bytes of the 16 at s that need an escape; bytes >= 0x80
// (UTF-8 sequences) never do.
#if FSJ_SSE2
inline uint32_t escape_mask16(const char *s, bool escape_del) {
  __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(s));
  __m128i ctrl = _mm_cmpeq_epi8(_mm_max_epu8(v, _mm_set1_epi8(0x1F)), _mm_set1_epi8(0x1F));
  __m128i m = _mm_or_si128(ctrl, _mm_or_si128(_mm_cmpeq_epi8(v, _mm_set1_epi8('"')),
                                              _mm_cmpeq_epi8(v, _mm_set1_epi8('\\'))));
  if (escape_del) {
    m = _mm_or_si128(m, _mm_cmpeq_epi8(v, _mm_set1_epi8(0x7F)));
  }
  return uint32_t(_mm_movemask_epi8(m));
}
#elif FSJ_NEON
inline uint64_t escape_mask16(const char *s, bool escape_del) {
  uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t *>(s));
  uint8x16_t m = vorrq_u8(vcleq_u8(v, vdupq_n_u8(0x1F)),
                          vorrq_u8(vceqq_u8(v, vdupq_n_u8('"')), vceqq_u8(v, vdupq_n_u8('\\'))));
  if (escape_del) {
    m = vorrq_u8(m, vceqq_u8(v, vdupq_n_u8(0x7F)));
  }
  // Four bits per byte.
  return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
}
#endif

// The escapes of the ASCII characters that need one, as 8 bytes to copy
// (the text, then padding) and the length in the last byte.
struct EscapeTable {
  char entry[128][8] = {};
  constexpr EscapeTable() {
    for (int c = 0; c < 128; c++) {
      char *e = entry[c];
      const char *hex = "0123456789abcdef";
      char short_form = c == '"' ? '"' : c == '\\' ? '\\' : c == '\b' ? 'b' : c == '\f' ? 'f'
                        : c == '\n' ? 'n' : c == '\r' ? 'r' : c == '\t' ? 't' : 0;
      if (short_form != 0) {
        e[0] = '\\';
        e[1] = short_form;
        e[7] = 2;
      } else if (c < 0x20 || c == 0x7F) {
        e[0] = '\\';
        e[1] = 'u';
        e[2] = '0';
        e[3] = '0';
        e[4] = hex[c >> 4];
        e[5] = hex[c & 0xF];
        e[7] = 6;
      }
    }
  }
};
constexpr EscapeTable ESCAPES;

// Writes the escape of the ASCII character c (one that needs it) at p, with
// room for 8 bytes; returns the new end.
inline char *write_escaped_ascii(char *p, uint8_t c) {
  memcpy(p, ESCAPES.entry[c], 8);
  return p + ESCAPES.entry[c][7];
}

#if FSJ_SSE2 || FSJ_NEON
// Writes the 16 bytes at s to p, escaping those in mask (from
// escape_mask16, not zero); p has the 16 bytes already. Every escape of the
// block is written before the next load: text where most characters need
// one (quotes, backslashes) would otherwise reload the block at each
// character. Out of line, as escapes are rare in most text.
FSJ_NOINLINE char *escape_block(char *p, const char *s, uint64_t mask) {
#if FSJ_NEON
  mask &= 0x8888888888888888ULL; // one bit per byte (of the four)
#endif
  char block[32];
  memcpy(block, s, 16);
  size_t done = 0; // bytes of the block written
  do {
#if FSJ_NEON
    size_t k = size_t(ctz64(mask)) / 4;
#else
    size_t k = size_t(ctz64(mask));
#endif
    p += k - done; // the bytes before k are in place
    p = write_escaped_ascii(p, uint8_t(block[k]));
    done = k + 1;
    memcpy(p, block + done, 16); // the rest of the block, speculative
    mask &= mask - 1;
  } while (mask != 0);
  return p + 16 - done;
}
#endif

// Copies s[0, len) to p, escaping the ASCII characters that need it; bytes
// >= 0x80 (UTF-8 sequences) are copied as they are. p must have room for
// 6 * len + 16 bytes. Returns the new end.
inline char *escape_into(char *p, const char *s, size_t len, bool escape_del) {
  size_t i = 0;
#if FSJ_SSE2 || FSJ_NEON
  while (i + 16 <= len) {
    auto mask = escape_mask16(s + i, escape_del);
    memcpy(p, s + i, 16); // speculative: overwritten below if needed
    if (mask == 0) {
      p += 16;
      i += 16;
      continue;
    }
    p = escape_block(p, s + i, uint64_t(mask));
    i += 16;
  }
#else
  // No SIMD (WebAssembly, other targets): 8 bytes at a time, so that under
  // 16 bytes are left for the tail.
  while (i + 16 <= len) {
    uint64_t w = load_u64(s + i);
    if (!word_needs_escape(w, escape_del)) {
      memcpy(p, &w, 8);
      p += 8;
      i += 8;
      continue;
    }
    for (size_t end = i + 8; i < end; i++) {
      uint8_t c = uint8_t(s[i]);
      if (byte_needs_escape(c, escape_del)) {
        p = write_escaped_ascii(p, c);
      } else {
        *p++ = char(c);
      }
    }
  }
#endif
  // The tail (under 16 bytes) as two overlapping words: fixed-size loads and
  // stores, no call to memcpy.
  size_t n = len - i;
  if (n >= 8) {
    uint64_t a = load_u64(s + i), b = load_u64(s + len - 8);
    if (!word_needs_escape(a, escape_del) && !word_needs_escape(b, escape_del)) {
      if (n > 8) { // the second word may overlap the first: store it first
        memcpy(p + n - 8, &b, 8);
      }
      memcpy(p, &a, 8);
      if (n <= 8) {
        memcpy(p + n - 8, &b, 8);
      }
      return p + n;
    }
  } else if (n >= 4) {
    uint32_t a, b;
    memcpy(&a, s + i, 4);
    memcpy(&b, s + len - 4, 4);
    if (!word_needs_escape(uint64_t(a) | (uint64_t(b) << 32), escape_del)) {
      memcpy(p + n - 4, &b, 4);
      memcpy(p, &a, 4);
      return p + n;
    }
  }
  for (; i < len; i++) {
    uint8_t c = uint8_t(s[i]);
    if (byte_needs_escape(c, escape_del)) {
      p = write_escaped_ascii(p, c);
    } else {
      *p++ = char(c);
    }
  }
  return p;
}

// With AVX-512 (x64, detected at run time), as orjson: 32 bytes at a time,
// and the tail in one masked load (masked bytes are not read, so it cannot
// fault). Stores 32 bytes at a time: p must have room for 6 * len + 32
// bytes, and must not overlap s.
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define FSJ_AVX512 1
bool has_avx512 = false;

// AVX-512F, BW and VL, with the vector and mask registers enabled by the
// operating system (macOS enables them on first use: the SSE2 code runs).
bool detect_avx512() {
  unsigned a, b, c, d;
  if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & (1u << 27))) { // OSXSAVE
    return false;
  }
  unsigned xcr0_lo, xcr0_hi;
  __asm__("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
  if ((xcr0_lo & 0xE6) != 0xE6) { // SSE, AVX, opmask and ZMM state
    return false;
  }
  if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) {
    return false;
  }
  return (b & (1u << 16)) && (b & (1u << 30)) && (b & (1u << 31)); // F, BW, VL
}

// The n bytes at s (n <= 32), with the escapes in mask m (two or more),
// written at p, which holds the bytes before the first escape. As
// escape_block: every escape of the block before the next load. Out of
// line: its stack buffer would weigh on every call of escape_into_avx512.
FSJ_NOINLINE char *escape_block32(char *p, const char *s, size_t n, uint32_t m) {
  char block[64] = {};
  memcpy(block, s, n);
  size_t done = 0; // bytes of the block written
  do {
    size_t k = size_t(ctz64(m));
    p += k - done; // the bytes before k are in place
    p = write_escaped_ascii(p, uint8_t(block[k]));
    done = k + 1;
    memcpy(p, block + done, 32); // the rest of the block, speculative
    m &= m - 1;
  } while (m != 0);
  return p + n - done;
}

__attribute__((target("avx512f,avx512bw,avx512vl"))) FSJ_NOINLINE char *
escape_into_avx512(char *p, const char *s, size_t len, bool escape_del) {
  const __m256i backslash = _mm256_set1_epi8('\\'), quote = _mm256_set1_epi8('"');
  const __m256i space = _mm256_set1_epi8(0x20), del = _mm256_set1_epi8(0x7F);
  for (;;) {
    bool full = len >= 32;
    __mmask32 live = full ? ~__mmask32(0) : __mmask32((uint32_t(1) << len) - 1);
    __m256i v = _mm256_maskz_loadu_epi8(live, s);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(p), v);
    uint32_t m = _mm256_cmpeq_epi8_mask(v, backslash) | _mm256_cmpeq_epi8_mask(v, quote) |
                 _mm256_cmplt_epu8_mask(v, space);
    if (escape_del) {
      m |= _mm256_cmpeq_epi8_mask(v, del);
    }
    m &= live;
    if (m != 0 && (m & (m - 1)) == 0) {
      // One escape (the usual case in text): write it, load again after it.
      size_t k = size_t(ctz64(m));
      p = write_escaped_ascii(p + k, uint8_t(s[k]));
      s += k + 1;
      len -= k + 1;
      continue;
    }
    if (m != 0) {
      size_t n = full ? 32 : len; // bytes of the block
      p = escape_block32(p, s, n, m);
      if (!full) {
        return p;
      }
      s += 32;
      len -= 32;
      continue;
    }
    if (!full) {
      return p + len;
    }
    p += 32;
    s += 32;
    len -= 32;
  }
}
#endif

// escape_into, with AVX-512 when available: p must have room for
// 6 * len + 32 bytes and must not overlap s.
inline char *escape_into_wide(char *p, const char *s, size_t len, bool escape_del) {
#if FSJ_AVX512
  if (has_avx512) {
    return escape_into_avx512(p, s, len, escape_del);
  }
#endif
  return escape_into(p, s, len, escape_del);
}

// Whether a str of the given kind (not ASCII) holds a character that json
// escapes with ensure_ascii=False: a control character, '"' or '\\'.
// Vectorized by the compiler.
template <class T> bool wide_needs_escape(const T *d, size_t n) {
  bool bad = false;
  for (size_t i = 0; i < n; i++) {
    T c = d[i];
    bad |= (c < 0x20) | (c == '"') | (c == '\\');
  }
  return bad;
}
// The same for an ASCII str, where json with ensure_ascii also escapes DEL.
inline bool ascii_str_needs_escape(const uint8_t *d, size_t n, bool escape_del) {
  return wide_needs_escape(d, n) || (escape_del && memchr(d, 0x7F, n) != nullptr);
}
inline bool wide_needs_escape(int kind, const void *data, size_t n) {
  return kind == PyUnicode_1BYTE_KIND   ? wide_needs_escape(static_cast<const uint8_t *>(data), n)
         : kind == PyUnicode_2BYTE_KIND ? wide_needs_escape(static_cast<const uint16_t *>(data), n)
                                        : wide_needs_escape(static_cast<const uint32_t *>(data), n);
}

// Stream: dump, which writes the output in chunks; dumps does not, and
// its loops have no check for it.
template <bool Stream> struct EncoderT {
  OutBuf out;
  bool ensure_ascii = true;
  bool ascii_output = true; // ensure_ascii, and ASCII separators and indent
  bool allow_nan = true;
  bool sort_keys = false;
  PyObject *default_fn = nullptr; // borrowed
  std::string item_sep = ", ";
  std::string key_sep = ": ";
  bool has_indent = false;
  std::string indent;
  int level = 0;
  std::vector<PyObject *> path; // containers being encoded
  // dump streams: once the output reaches flush_at bytes, it goes to
  // write (fp.write) between two items of a container. dumps never flushes.
  size_t flush_at = SIZE_MAX;
  size_t flush_limit = SIZE_MAX; // flush_at, less the size of the pieces
  PyObject *write = nullptr;   // borrowed
  size_t chars_written = 0;    // characters passed to write so far

  // With str output (dumps and dump), a long str that needs no escape (an
  // ASCII one, or any with ensure_ascii=False) is not copied, nor transcoded
  // to UTF-8 and back: the output is a list of pieces, the str itself
  // between the text before and after it (decoded from the buffer). dumps
  // joins them, dump writes them.
  bool str_pieces = false;
  std::vector<PyObject *> pieces; // new references
  static constexpr size_t PIECE_MIN = 1024; // characters
  // An ASCII str is copied, not transcoded: worth a piece when longer.
  static constexpr size_t ASCII_PIECE_MIN = 2 * PIECE_MIN;

  EncoderT() = default;
  EncoderT(const EncoderT &) = delete;
  EncoderT &operator=(const EncoderT &) = delete;
  ~EncoderT() {
    for (PyObject *p : pieces) {
      Py_DECREF(p);
    }
  }

  // The buffer as a str: valid UTF-8, since it is cut between characters.
  PyObject *buffer_str() {
    return ascii_output ? new_ascii(out.data(), out.size())
                        : new_from_utf8(out.data(), out.size());
  }

  // Moves the buffer to the pieces.
  int cut_piece() {
    if (out.len == 0) {
      return ENCODE_OK;
    }
    PyObject *s = buffer_str();
    if (s == nullptr) {
      return ENCODE_ERROR;
    }
    pieces.push_back(s);
    consume(out.len);
    out.len = 0;
    return ENCODE_OK;
  }

  // The whole output, as a str (dumps).
  PyObject *result() {
    if (pieces.empty()) {
      return buffer_str();
    }
    if (cut_piece() != ENCODE_OK) {
      return nullptr;
    }
    PyObject *list = PyList_New(Py_ssize_t(pieces.size()));
    if (list == nullptr) {
      return nullptr;
    }
    for (size_t i = 0; i < pieces.size(); i++) {
      PyList_SET_ITEM(list, Py_ssize_t(i), pieces[i]); // steals the reference
    }
    pieces.clear();
    PyObject *empty = PyUnicode_New(0, 0);
    PyObject *r = empty == nullptr ? nullptr : PyUnicode_Join(empty, list);
    Py_XDECREF(empty);
    Py_DECREF(list);
    return r;
  }

  // Passes str s to write.
  int write_str(PyObject *s) {
    size_t n = size_t(PyUnicode_GET_LENGTH(s));
    PyObject *r = PyObject_CallOneArg(write, s);
    if (r == nullptr) {
      return ENCODE_ERROR;
    }
    Py_DECREF(r);
    chars_written += n;
    return ENCODE_OK;
  }

  // Passes the output to write. Flushes happen between items, so the
  // output ends with a whole UTF-8 character.
  FSJ_NOINLINE int flush() {
    int rc = ENCODE_OK;
    for (size_t i = 0; i < pieces.size(); i++) {
      if (rc == ENCODE_OK) {
        rc = write_str(pieces[i]);
      }
      Py_DECREF(pieces[i]);
    }
    pieces.clear();
    flush_limit = flush_at;
    if (rc != ENCODE_OK || out.len == 0) {
      return rc;
    }
    PyObject *s = buffer_str();
    if (s == nullptr) {
      return ENCODE_ERROR;
    }
    rc = write_str(s);
    Py_DECREF(s);
    out.len = 0;
    return rc;
  }
  // The pieces count toward the next flush.
  void consume(size_t n) { flush_limit = flush_limit > n ? flush_limit - n : 0; }
  inline int maybe_flush() {
    if constexpr (Stream) {
      return FSJ_UNLIKELY(out.len >= flush_limit) ? flush() : ENCODE_OK;
    } else {
      return ENCODE_OK;
    }
  }

  void newline_indent() {
    out.push_back('\n');
    for (int i = 0; i < level; i++) {
      out.append(indent);
    }
  }

  // What precedes each element of a container, and what closes it.
  void begin_item(bool first) {
    if (!first) {
      out.append(item_sep);
    }
    if (has_indent) {
      newline_indent();
    }
  }

  void close(char bracket) {
    level--;
    if (has_indent) {
      newline_indent();
    }
    out.push_back(bracket);
  }

  inline bool ascii_needs_escape(uint8_t c) const {
    return byte_needs_escape(c, ensure_ascii);
  }

  // Writes the code units s[0, len) with every non-ASCII character escaped
  // (ensure_ascii). p must have room for 12 * len bytes.
  template <typename T>
  inline char *write_ascii_escaped(char *p, const T *s, size_t len) const {
    for (size_t i = 0; i < len; i++) {
      uint32_t c = s[i];
      if (c < 0x80 && !ascii_needs_escape(uint8_t(c))) {
        *p++ = char(c);
      } else {
        p = write_escaped(p, c);
      }
    }
    return p;
  }

  // A long str that needs no escape, as a piece (out of line: it would
  // weigh on encode_str). NOT_A_PIECE when it needs an escape.
  static constexpr int NOT_A_PIECE = 2;
  FSJ_NOINLINE int encode_str_piece(PyObject *s, int kind, const void *data, size_t len) {
    if (PyUnicode_IS_ASCII(s) ? ascii_str_needs_escape(static_cast<const uint8_t *>(data), len, ensure_ascii)
                              : wide_needs_escape(kind, data, len)) {
      return NOT_A_PIECE;
    }
    out.push_back('"');
    if (cut_piece() != ENCODE_OK) {
      return ENCODE_ERROR;
    }
    pieces.push_back(Py_NewRef(s));
    consume(len * size_t(kind));
    out.push_back('"');
    return ENCODE_OK;
  }

  // The leaf encoders are out of line, which keeps the frames of the
  // recursive encode small (json.dumps handles deep nesting, so must we).
  FSJ_NOINLINE int encode_str(PyObject *s) {
    size_t len = size_t(PyUnicode_GET_LENGTH(s));
    if (PyUnicode_IS_ASCII(s)) {
      if (str_pieces && len >= ASCII_PIECE_MIN && PyUnicode_CheckExact(s)) {
        int rc = encode_str_piece(s, PyUnicode_1BYTE_KIND, PyUnicode_DATA(s), len);
        if (rc != NOT_A_PIECE) {
          return rc;
        }
      }
      char *p = out.reserve(6 * len + 34);
      *p++ = '"';
      p = escape_into_wide(p, static_cast<const char *>(PyUnicode_DATA(s)), len, ensure_ascii);
      *p++ = '"';
      out.len = size_t(p - out.buf);
      return ENCODE_OK;
    }
    int kind = PyUnicode_KIND(s);
    const void *data = PyUnicode_DATA(s);
    if (ensure_ascii) {
      char *p = out.reserve(12 * len + 2);
      *p++ = '"';
      if (kind == PyUnicode_1BYTE_KIND) {
        p = write_ascii_escaped(p, static_cast<const uint8_t *>(data), len);
      } else if (kind == PyUnicode_2BYTE_KIND) {
        p = write_ascii_escaped(p, static_cast<const uint16_t *>(data), len);
      } else {
        p = write_ascii_escaped(p, static_cast<const uint32_t *>(data), len);
      }
      *p++ = '"';
      out.len = size_t(p - out.buf);
      return ENCODE_OK;
    }
    if (str_pieces && len >= PIECE_MIN && PyUnicode_CheckExact(s)) {
      int rc = encode_str_piece(s, kind, data, len);
      if (rc != NOT_A_PIECE) {
        return rc;
      }
    }
    // UTF-8 output: transcode with simdutf, then escape the few ASCII
    // characters that need it. simdutf rejects lone surrogates, which json
    // keeps in its str output: those strings go to json.dumps.
    size_t utf8_max = (kind == PyUnicode_1BYTE_KIND ? 2 : kind == PyUnicode_2BYTE_KIND ? 3 : 4) * len;
    char *p = out.reserve(utf8_max + 6 * utf8_max + 18);
    char *tmp = p + 6 * utf8_max + 18; // transcode past the room for the escaped copy
    size_t n;
    if (kind == PyUnicode_1BYTE_KIND) {
      n = simdutf::convert_latin1_to_utf8(static_cast<const char *>(data), len, tmp);
    } else if (kind == PyUnicode_2BYTE_KIND) {
      // A str may hold a high and a low surrogate as two code points; json
      // keeps them apart, but simdutf would join them into one character.
      const uint16_t *u = static_cast<const uint16_t *>(data);
      bool surrogate = false;
      for (size_t i = 0; i < len; i++) {
        surrogate |= (u[i] & 0xF800) == 0xD800;
      }
      if (surrogate) {
        return ENCODE_FALLBACK;
      }
      n = simdutf::convert_utf16_to_utf8(static_cast<const char16_t *>(data), len, tmp);
    } else {
      n = simdutf::convert_utf32_to_utf8(static_cast<const char32_t *>(data), len, tmp);
    }
    if (n == 0 && len != 0) {
      return ENCODE_FALLBACK; // a lone surrogate cannot be UTF-8
    }
    *p++ = '"';
    p = escape_into(p, tmp, n, ensure_ascii);
    *p++ = '"';
    out.len = size_t(p - out.buf);
    return ENCODE_OK;
  }

  FSJ_NOINLINE int encode_int(PyObject *o) {
    int overflow = 0;
    long long v = PyLong_AsLongLongAndOverflow(o, &overflow);
    if (overflow == 0) {
      if (v == -1 && PyErr_Occurred()) {
        return ENCODE_ERROR;
      }
      append_i64(out, v);
      return ENCODE_OK;
    }
    // int.__repr__, as json does (an int subclass may override __repr__).
    PyObject *r = PyLong_Type.tp_repr(o);
    if (r == nullptr) {
      return ENCODE_ERROR;
    }
    Py_ssize_t n;
    const char *p = PyUnicode_AsUTF8AndSize(r, &n);
    if (p != nullptr) {
      out.append(p, size_t(n));
    }
    Py_DECREF(r);
    return p == nullptr ? ENCODE_ERROR : ENCODE_OK;
  }

  FSJ_NOINLINE int encode_float(double v) {
    if (std::isfinite(v)) {
      append_float<false>(out, v);
      return ENCODE_OK;
    }
    if (!allow_nan) {
      return ENCODE_FALLBACK;
    }
    out.append(std::isnan(v) ? "NaN" : v > 0 ? "Infinity" : "-Infinity");
    return ENCODE_OK;
  }

  bool on_path(PyObject *o) const {
    for (PyObject *p : path) {
      if (p == o) {
        return true;
      }
    }
    return false;
  }

  FSJ_NOINLINE int encode_key(PyObject *key) {
    if (PyUnicode_Check(key)) {
      return encode_str(key);
    }
    if (PyFloat_Check(key)) {
      out.push_back('"');
      int rc = encode_float(PyFloat_AS_DOUBLE(key));
      out.push_back('"');
      return rc;
    }
    if (key == Py_True || key == Py_False || key == Py_None) {
      out.append(key == Py_True ? "\"true\"" : key == Py_False ? "\"false\"" : "\"null\"");
      return ENCODE_OK;
    }
    if (PyLong_Check(key)) {
      out.push_back('"');
      int rc = encode_int(key);
      out.push_back('"');
      return rc;
    }
    return ENCODE_FALLBACK; // json raises TypeError (or skips the key)
  }

  FSJ_NOINLINE int encode_item(PyObject *key, PyObject *value, bool first) {
    begin_item(first);
    int rc = encode_key(key);
    if (rc != ENCODE_OK) {
      return rc;
    }
    out.append(key_sep);
    return encode(value);
  }

  FSJ_NOINLINE int encode_dict(PyObject *o) {
    if (PyDict_GET_SIZE(o) == 0) {
      out.append("{}");
      return ENCODE_OK;
    }
    out.push_back('{');
    level++;
    int rc = ENCODE_OK;
#ifdef Py_GIL_DISABLED
    bool snapshot = true; // another thread may change the dict
#else
    // Python code (default, key comparisons) may change the dict. fp.write
    // may too, but the dict is not copied for it: PyDict_Next checks its
    // bounds and we hold the key and the value, and json's C encoder also
    // iterates over the live dict while calling Python code.
    bool snapshot = sort_keys || default_fn != nullptr || !PyDict_CheckExact(o);
#endif
    if (snapshot) {
      PyObject *items = PyDict_CheckExact(o) ? PyDict_Items(o) : PyMapping_Items(o);
      if (items == nullptr || (sort_keys && PyList_Sort(items) < 0)) {
        Py_XDECREF(items);
        return ENCODE_ERROR;
      }
      for (Py_ssize_t i = 0; rc == ENCODE_OK && i < PyList_GET_SIZE(items); i++) {
        PyObject *pair = PyList_GET_ITEM(items, i);
        if (!PyTuple_Check(pair) || PyTuple_GET_SIZE(pair) != 2) {
          rc = ENCODE_FALLBACK;
          break;
        }
        rc = encode_item(PyTuple_GET_ITEM(pair, 0), PyTuple_GET_ITEM(pair, 1), i == 0);
        if (rc == ENCODE_OK) {
          rc = maybe_flush();
        }
      }
      Py_DECREF(items);
    } else {
      Py_ssize_t pos = 0;
      PyObject *key, *value;
      bool first = true;
      while (rc == ENCODE_OK && PyDict_Next(o, &pos, &key, &value)) {
        Py_INCREF(key);
        Py_INCREF(value);
        rc = encode_item(key, value, first);
        // Hold key and value across the flush: fp.write may change the dict.
        if (rc == ENCODE_OK) {
          rc = maybe_flush();
        }
        Py_DECREF(key);
        Py_DECREF(value);
        first = false;
      }
    }
    if (rc == ENCODE_OK) {
      close('}');
    }
    return rc;
  }

  FSJ_NOINLINE int encode_list(PyObject *o) {
    bool is_list = PyList_Check(o);
    Py_ssize_t n = is_list ? PyList_GET_SIZE(o) : PyTuple_GET_SIZE(o);
    if (n == 0) {
      out.append("[]");
      return ENCODE_OK;
    }
    out.push_back('[');
    level++;
    for (Py_ssize_t i = 0;; i++) {
      PyObject *item = is_list ? list_item(o, i)
                       : i < n ? Py_NewRef(PyTuple_GET_ITEM(o, i))
                               : nullptr;
      if (item == nullptr) {
        break;
      }
      begin_item(i == 0);
      int rc = encode(item);
      Py_DECREF(item);
      if (rc == ENCODE_OK) {
        rc = maybe_flush();
      }
      if (rc != ENCODE_OK) {
        return rc;
      }
    }
    close(']');
    return ENCODE_OK;
  }

  int encode(PyObject *o) {
    if (o == Py_None) {
      out.append("null");
      return ENCODE_OK;
    }
    if (o == Py_True) {
      out.append("true");
      return ENCODE_OK;
    }
    if (o == Py_False) {
      out.append("false");
      return ENCODE_OK;
    }
    if (PyUnicode_Check(o)) {
      return encode_str(o);
    }
    if (PyLong_Check(o)) {
      return encode_int(o);
    }
    if (PyFloat_Check(o)) {
      return encode_float(PyFloat_AS_DOUBLE(o));
    }
    bool container = PyList_Check(o) || PyTuple_Check(o) || PyDict_Check(o);
    if (!container && default_fn == nullptr) {
      return ENCODE_FALLBACK; // json raises TypeError
    }
    if (on_path(o)) {
      return ENCODE_FALLBACK; // json raises "Circular reference detected"
    }
    if (Py_EnterRecursiveCall(" while encoding a JSON object")) {
      return ENCODE_ERROR;
    }
    path.push_back(o);
    int rc;
    if (PyDict_Check(o)) {
      rc = encode_dict(o);
    } else if (container) {
      rc = encode_list(o);
    } else {
      PyObject *r = PyObject_CallOneArg(default_fn, o);
      rc = r == nullptr ? ENCODE_ERROR : encode(r);
      Py_XDECREF(r);
    }
    path.pop_back();
    Py_LeaveRecursiveCall();
    return rc;
  }
};

PyObject *json_dumps = nullptr;

// Reads the json.dumps keywords. Returns false when the call should go to
// json.dumps (unknown or unusual arguments); sets an error and returns false
// with *error set on failure.
template <class Encoder> bool configure(Encoder &e, PyObject *kwargs, bool *error) {
  *error = false;
  if (kwargs == nullptr) {
    return true;
  }
  PyObject *separators = Py_None;
  PyObject *indent = Py_None;
  Py_ssize_t pos = 0;
  PyObject *k, *v;
  while (PyDict_Next(kwargs, &pos, &k, &v)) {
    const char *name = PyUnicode_AsUTF8(k);
    if (name == nullptr) {
      *error = true;
      return false;
    }
    int truth = -2;
    if (strcmp(name, "ensure_ascii") == 0 || strcmp(name, "allow_nan") == 0 ||
        strcmp(name, "sort_keys") == 0 || strcmp(name, "skipkeys") == 0 ||
        strcmp(name, "check_circular") == 0) {
      truth = PyObject_IsTrue(v);
      if (truth < 0) {
        *error = true;
        return false;
      }
    }
    if (strcmp(name, "ensure_ascii") == 0) {
      e.ensure_ascii = truth;
    } else if (strcmp(name, "allow_nan") == 0) {
      e.allow_nan = truth;
    } else if (strcmp(name, "sort_keys") == 0) {
      e.sort_keys = truth;
    } else if (strcmp(name, "skipkeys") == 0) {
      if (truth) {
        return false;
      }
    } else if (strcmp(name, "check_circular") == 0) {
      // Cycles go to json.dumps, which honors the flag.
    } else if (strcmp(name, "default") == 0) {
      if (v != Py_None) {
        e.default_fn = v;
      }
    } else if (strcmp(name, "cls") == 0) {
      if (v != Py_None) {
        return false;
      }
    } else if (strcmp(name, "indent") == 0) {
      indent = v;
    } else if (strcmp(name, "separators") == 0) {
      separators = v;
    } else {
      return false; // json.dumps passes other keywords to cls
    }
  }
  if (indent != Py_None) {
    e.has_indent = true;
    e.item_sep = ",";
    if (PyLong_Check(indent)) {
      long n = PyLong_AsLong(indent);
      if (n == -1 && PyErr_Occurred()) {
        PyErr_Clear();
        return false;
      }
      e.indent.assign(n > 0 ? size_t(n) : 0, ' ');
    } else if (PyUnicode_Check(indent)) {
      Py_ssize_t n;
      const char *s = PyUnicode_AsUTF8AndSize(indent, &n);
      if (s == nullptr) {
        PyErr_Clear();
        return false;
      }
      e.indent.assign(s, size_t(n));
    } else {
      return false;
    }
  }
  if (separators != Py_None) {
    if (!(PyTuple_Check(separators) || PyList_Check(separators)) ||
        PySequence_Fast_GET_SIZE(separators) != 2) {
      return false;
    }
    PyObject *a = PySequence_Fast_GET_ITEM(separators, 0);
    PyObject *b = PySequence_Fast_GET_ITEM(separators, 1);
    if (!PyUnicode_Check(a) || !PyUnicode_Check(b)) {
      return false;
    }
    Py_ssize_t na, nb;
    const char *sa = PyUnicode_AsUTF8AndSize(a, &na);
    const char *sb = PyUnicode_AsUTF8AndSize(b, &nb);
    if (sa == nullptr || sb == nullptr) {
      PyErr_Clear();
      return false;
    }
    e.item_sep.assign(sa, size_t(na));
    e.key_sep.assign(sb, size_t(nb));
  }
  // Separators and indentation are copied as UTF-8, so they decide whether
  // the output can be built as an ASCII string.
  e.ascii_output = e.ensure_ascii;
  for (const std::string *s : {&e.item_sep, &e.key_sep, &e.indent}) {
    for (char c : *s) {
      if (uint8_t(c) >= 0x80) {
        e.ascii_output = false;
      }
    }
  }
  return true;
}

PyObject *dumps(PyObject *, PyObject *args, PyObject *kwargs) {
  EncoderT<false> e;
  bool error = false;
  if (PyTuple_GET_SIZE(args) != 1 || !configure(e, kwargs, &error)) {
    return error ? nullptr : PyObject_Call(json_dumps, args, kwargs);
  }
  e.str_pieces = true;
  int rc;
  try {
    rc = e.encode(PyTuple_GET_ITEM(args, 0));
  } catch (const std::bad_alloc &) {
    return PyErr_NoMemory();
  }
  if (rc == ENCODE_ERROR) {
    return nullptr;
  }
  if (rc == ENCODE_FALLBACK) {
    return PyObject_Call(json_dumps, args, kwargs);
  }
  return e.result();
}

// ---------------------------------------------------------------------------
// dumpb: the output of orjson.dumps (compact UTF-8 bytes), with its
// arguments (default, option) and errors, for the JSON types: str, int,
// float, bool, None, list, tuple, dict, their subclasses, and enums. The
// other types orjson serializes natively (dataclasses, datetime, UUID,
// numpy) go to default.
// ---------------------------------------------------------------------------
enum : unsigned long {
  OPT_INDENT_2 = 1,
  OPT_NON_STR_KEYS = 4,
  OPT_SORT_KEYS = 32,
  OPT_STRICT_INTEGER = 64,
  OPT_PASSTHROUGH_SUBCLASS = 256,
  OPT_APPEND_NEWLINE = 1024,
  OPT_ALL = 4095, // orjson's options; the others concern types we do not serialize
};
constexpr int ORJSON_MAX_DEPTH = 254;
PyObject *EnumType = nullptr; // enum.Enum

// The most UTF-8 bytes the text of the str s (not ASCII) can take.
inline size_t utf8_max_length(PyObject *s) {
  int kind = PyUnicode_KIND(s);
  return size_t(PyUnicode_GET_LENGTH(s)) *
         (kind == PyUnicode_1BYTE_KIND ? 2 : kind == PyUnicode_2BYTE_KIND ? 3 : 4);
}

// Writes the text of the str s (not ASCII) to dst as UTF-8, with simdutf;
// dst has room for utf8_max_length(s) bytes. Returns the length, or -1 when
// s holds a surrogate (as PyUnicode_AsUTF8AndSize, which fails then; no
// exception is set). Unlike PyUnicode_AsUTF8AndSize, it leaves no UTF-8 copy
// on the str: a str built for one serialization would carry it for nothing.
FSJ_NOINLINE Py_ssize_t str_to_utf8(PyObject *s, char *dst) {
  size_t len = size_t(PyUnicode_GET_LENGTH(s));
  const void *data = PyUnicode_DATA(s);
  size_t n;
  switch (PyUnicode_KIND(s)) {
  case PyUnicode_1BYTE_KIND:
    return Py_ssize_t(simdutf::convert_latin1_to_utf8(static_cast<const char *>(data), len, dst));
  case PyUnicode_2BYTE_KIND: {
    // simdutf would join a high and a low surrogate (two code points in a
    // str) into one character: any surrogate is an error.
    const uint16_t *u = static_cast<const uint16_t *>(data);
    bool surrogate = false;
    for (size_t i = 0; i < len; i++) {
      surrogate |= (u[i] & 0xF800) == 0xD800;
    }
    if (surrogate) {
      return -1;
    }
    n = simdutf::convert_utf16_to_utf8(static_cast<const char16_t *>(data), len, dst);
    break;
  }
  default:
    n = simdutf::convert_utf32_to_utf8(static_cast<const char32_t *>(data), len, dst);
    break;
  }
  return n == 0 && len != 0 ? -1 : Py_ssize_t(n); // simdutf rejects surrogates in UTF-32
}

// The index of the first byte of s[0, n) that needs an escape (no DEL), or n.
inline size_t first_escape(const char *s, size_t n) {
  size_t i = 0;
#if FSJ_SSE2 || FSJ_NEON
  for (; i + 16 <= n; i += 16) {
    auto mask = escape_mask16(s + i, false);
    if (mask != 0) {
#if FSJ_SSE2
      return i + size_t(ctz64(mask));
#else
      return i + size_t(ctz64(mask)) / 4;
#endif
    }
  }
#else
  // No SIMD: skip 8 bytes at a time; the byte loop below finds the exact one.
  while (i + 8 <= n && !word_needs_escape(load_u64(s + i), false)) {
    i += 8;
  }
#endif
  while (i < n && !byte_needs_escape(uint8_t(s[i]), false)) {
    i++;
  }
  return i;
}

struct OrjsonEncoder {
  OutBuf out{true};
  EncodedKey *keys = g_thread_parser.encoded_keys; // fetched once: TLS is slow
  PyObject *default_fn = nullptr; // borrowed
  unsigned long opts = 0;
  int depth = 0;         // containers being encoded
  int default_calls = 0; // nested calls to default
  // With borrowed, the items of containers are not referenced, as with
  // orjson: fast, and safe as long as no Python code runs, as none does for
  // the exact types. Python code (default, enum values, dict subclasses)
  // sets restart instead, and dumpb encodes again without borrowed.
  bool borrowed = false;
  bool restart = false;

  int fail(const char *msg) {
    PyErr_SetString(PyExc_TypeError, msg);
    return -1;
  }

  // Before running Python code: -1 (no exception) to start again when the
  // items are borrowed, else 0.
  int python_may_run() {
    if (borrowed) {
      restart = true;
      return -1;
    }
    return 0;
  }

  // As orjson: an instance of a class made by enum.EnumType.
  static bool is_enum(PyObject *o) {
    return reinterpret_cast<PyObject *>(Py_TYPE(o))->ob_type == Py_TYPE(EnumType);
  }

  void newline() {
    size_t n = 1 + 2 * size_t(depth);
    char *p = out.reserve(n);
    p[0] = '\n';
    memset(p + 1, ' ', n - 1);
    out.len += n;
  }

  // A str that is not compact ASCII: transcoded to UTF-8 in place in the
  // output, then escaped from the first byte that needs it (if any).
  FSJ_NOINLINE int encode_non_ascii_str(PyObject *s) {
    size_t max = utf8_max_length(s);
    char *w = out.reserve(max + 2);
    *w = '"';
    Py_ssize_t r = str_to_utf8(s, w + 1);
    if (r < 0) {
      return fail("str is not valid UTF-8: surrogates not allowed");
    }
    size_t n = size_t(r);
    size_t i = first_escape(w + 1, n);
    if (i == n) {
      w[n + 1] = '"';
      out.len += n + 2;
      return 0;
    }
    // Escape the rest, s[i, n), moved past the room its escapes need.
    size_t start = out.len + 1 + i; // where the escaped rest goes
    size_t rest = n - i;
    char *b = out.reserve(1 + i + 7 * rest + 34) - out.len; // keeps the bytes past len
    char *src = b + start + 6 * rest + 32;
    memmove(src, b + start, rest);
    char *e = escape_into_wide(b + start, src, rest, false);
    *e++ = '"';
    out.len = size_t(e - out.buf);
    return 0;
  }

  int encode_str(PyObject *s) {
    Py_ssize_t n;
    const char *p;
    if (PyUnicode_IS_COMPACT_ASCII(s)) {
      p = static_cast<const char *>(PyUnicode_DATA(s));
      n = PyUnicode_GET_LENGTH(s);
#if FSJ_LITTLE_ENDIAN
      if (n < 8) {
        // One load: the 8 bytes ending with the terminating NUL, within the
        // object (the text follows a header of 40 bytes or more).
        uint64_t w = load_u64(p + n - 7) >> (8 * (7 - n));
        if ((escape_bits(w, false) & ((uint64_t(1) << (8 * n)) - 1)) == 0) {
          char *d = out.reserve(18);
          d[0] = '"';
          memcpy(d + 1, &w, 8);
          d[n + 1] = '"';
          out.len += size_t(n) + 2;
          return 0;
        }
      }
#endif
    } else {
      return encode_non_ascii_str(s);
    }
    char *w = out.reserve(6 * size_t(n) + 34);
    *w++ = '"';
    w = escape_into_wide(w, p, size_t(n), false);
    *w++ = '"';
    out.len = size_t(w - out.buf);
    return 0;
  }

  FSJ_NOINLINE int encode_int(PyObject *o) {
    int overflow = 0;
    long long v = PyLong_AsLongLongAndOverflow(o, &overflow);
    if (overflow == 0) {
      if (v == -1 && PyErr_Occurred()) {
        return -1;
      }
      if ((opts & OPT_STRICT_INTEGER) && (v > 9007199254740991LL || v < -9007199254740991LL)) {
        return fail("Integer exceeds 53-bit range");
      }
      append_i64(out, v);
      return 0;
    }
    if (overflow > 0) {
      unsigned long long u = PyLong_AsUnsignedLongLong(o);
      if (u == (unsigned long long)-1 && PyErr_Occurred()) {
        PyErr_Clear();
      } else {
        if (opts & OPT_STRICT_INTEGER) {
          return fail("Integer exceeds 53-bit range");
        }
        append_u64(out, u);
        return 0;
      }
    }
    return fail("Integer exceeds 64-bit range");
  }

  static void encode_float_into(OutBuf &o, double v) {
    if (std::isfinite(v)) {
      append_float<true>(o, v);
    } else {
      o.append("null", 4);
    }
  }

  void encode_float(double v) { encode_float_into(out, v); }

  void key_separator() {
    if (opts & OPT_INDENT_2) {
      out.append(": ", 2);
    } else {
      out.push_back(':');
    }
  }

  // An exact str key with its separators, when its text is not in the cache
  // (or with indent). A key enters the cache the second time it is seen.
  FSJ_NOINLINE int encode_str_key_miss(PyObject *k, EncodedKey *e, bool first) {
    separate(first);
    size_t start = out.len;
    if (encode_str(k) < 0) {
      return -1;
    }
    size_t n = out.len - start;
    if (e == nullptr || e->key == k) {
      // No cache, or in the cache (with indent).
    } else if (e->seen != k) {
      e->seen = k;
    } else if (n <= ENCODED_KEY_MAX) {
      out.reserve(ENCODED_KEY_MAX); // the copy reads a whole entry
      Py_INCREF(k);
      Py_XDECREF(e->key);
      e->key = k;
      e->len = uint32_t(n);
      memcpy(e->text, out.buf + start, ENCODED_KEY_MAX);
    }
    key_separator();
    return 0;
  }

  // A dict entry without OPT_NON_STR_KEYS or OPT_SORT_KEYS: the key must be
  // an exact str (not a subclass, as with orjson).
  FSJ_ALWAYS_INLINE int encode_entry(PyObject *key, PyObject *value, bool first) {
    if (!PyUnicode_CheckExact(key)) {
      return fail("Dict key must be str");
    }
    EncodedKey *e = keys == nullptr ? nullptr
                                    : &keys[(reinterpret_cast<uintptr_t>(key) >> 4) &
                                            (ENCODED_KEY_CACHE_SIZE - 1)];
    if (e != nullptr && e->key == key && !(opts & OPT_INDENT_2)) {
      char *d = out.reserve(ENCODED_KEY_MAX + 2);
      *d = ',';
      d += !first;
      memcpy(d, e->text, ENCODED_KEY_MAX);
      d[e->len] = ':';
      out.len = size_t(d + e->len + 1 - out.buf);
    } else if (encode_str_key_miss(key, e, first) < 0) {
      return -1;
    }
    return encode(value);
  }

  static int utf8_of(PyObject *s, std::string &text) {
    if (PyUnicode_IS_COMPACT_ASCII(s)) {
      text.assign(static_cast<const char *>(PyUnicode_DATA(s)), size_t(PyUnicode_GET_LENGTH(s)));
      return 0;
    }
    text.resize(utf8_max_length(s));
    Py_ssize_t n = str_to_utf8(s, &text[0]);
    if (n < 0) {
      PyErr_SetString(PyExc_TypeError, "str is not valid UTF-8: surrogates not allowed");
      return -1;
    }
    text.resize(size_t(n));
    return 0;
  }

  // The text of a key other than an exact str, with OPT_NON_STR_KEYS. As
  // orjson: OPT_PASSTHROUGH_SUBCLASS does not apply, int keys may exceed 53
  // bits, and a float subclass is not accepted.
  int non_str_key(PyObject *k, std::string &text) {
    if (PyUnicode_Check(k)) {
      return utf8_of(k, text);
    }
    if (k == Py_None || k == Py_True || k == Py_False) {
      text = k == Py_None ? "null" : k == Py_True ? "true" : "false";
      return 0;
    }
    char buf[64];
    char *end;
    if (PyLong_Check(k)) {
      int overflow = 0;
      long long v = PyLong_AsLongLongAndOverflow(k, &overflow);
      if (overflow == 0) {
        if (v == -1 && PyErr_Occurred()) {
          return -1;
        }
        char *p = buf;
        *p = '-';
        p += v < 0;
        end = write_u64(p, v < 0 ? uint64_t(0) - uint64_t(v) : uint64_t(v));
      } else {
        unsigned long long u = overflow > 0 ? PyLong_AsUnsignedLongLong(k) : (unsigned long long)-1;
        if (u == (unsigned long long)-1 && (overflow < 0 || PyErr_Occurred())) {
          PyErr_Clear();
          return fail("Dict integer key must be within 64-bit range");
        }
        end = write_u64(buf, u);
      }
      text.assign(buf, size_t(end - buf));
      return 0;
    }
    if (PyFloat_CheckExact(k)) {
      OutBuf tmp;
      encode_float_into(tmp, PyFloat_AS_DOUBLE(k));
      text.assign(tmp.data(), tmp.size());
      return 0;
    }
    if (is_enum(k)) {
      if (python_may_run() < 0) {
        return -1;
      }
      PyObject *value = PyObject_GetAttrString(k, "value");
      if (value == nullptr) {
        return -1;
      }
      int rc = PyUnicode_CheckExact(value) ? utf8_of(value, text) : non_str_key(value, text);
      Py_DECREF(value);
      return rc;
    }
    return fail("Dict key must a type serializable with OPT_NON_STR_KEYS");
  }

  int open(char bracket) {
    if (++depth > ORJSON_MAX_DEPTH) {
      return fail("Recursion limit reached");
    }
    out.push_back(bracket);
    return 0;
  }

  void close(char bracket) {
    depth--;
    if (opts & OPT_INDENT_2) {
      newline();
    }
    out.push_back(bracket);
  }

  void separate(bool first) {
    if (!first) {
      out.push_back(',');
    }
    if (opts & OPT_INDENT_2) {
      newline();
    }
  }

  FSJ_NOINLINE int encode_list(PyObject *o) {
    bool is_list = PyList_Check(o);
    Py_ssize_t n = is_list ? PyList_GET_SIZE(o) : PyTuple_GET_SIZE(o);
    if (depth >= ORJSON_MAX_DEPTH) { // empty containers count too
      return fail("Recursion limit reached");
    }
    if (n == 0) {
      out.append("[]", 2);
      return 0;
    }
    if (open('[') < 0) {
      return -1;
    }
    if (borrowed) {
      PyObject **items = is_list ? reinterpret_cast<PyListObject *>(o)->ob_item
                                 : reinterpret_cast<PyTupleObject *>(o)->ob_item;
      for (Py_ssize_t i = 0; i < n; i++) {
        separate(i == 0);
        if (encode(items[i]) < 0) {
          return -1;
        }
      }
    } else {
#ifdef Py_GIL_DISABLED
      if (encode_items_locked(o, is_list) < 0) {
        return -1;
      }
#else
      for (Py_ssize_t i = 0;; i++) {
        PyObject *item = is_list ? list_item(o, i)
                         : i < n ? Py_NewRef(PyTuple_GET_ITEM(o, i))
                                 : nullptr;
        if (item == nullptr) {
          break;
        }
        separate(i == 0);
        int rc = encode(item);
        Py_DECREF(item);
        if (rc < 0) {
          return -1;
        }
      }
#endif
    }
    close(']');
    return 0;
  }

  // With OPT_NON_STR_KEYS or OPT_SORT_KEYS: the text of every key first (so
  // its errors come before those of the values, as with orjson), sorted by
  // UTF-8 with OPT_SORT_KEYS.
  FSJ_NOINLINE int encode_dict_collected(PyObject *o, PyObject *items) {
    struct Entry {
      std::string key;
      PyObject *value;
    };
    std::vector<Entry> entries;
    entries.reserve(size_t(PyDict_GET_SIZE(o)));
    Py_ssize_t pos = 0, i = 0;
    PyObject *key, *value;
    for (;;) {
      if (items != nullptr) {
        if (i == PyList_GET_SIZE(items)) {
          break;
        }
        PyObject *pair = PyList_GET_ITEM(items, i++);
        key = PyTuple_GET_ITEM(pair, 0);
        value = PyTuple_GET_ITEM(pair, 1);
      } else if (!PyDict_Next(o, &pos, &key, &value)) {
        break;
      }
      entries.push_back({std::string(), value});
      int rc = PyUnicode_CheckExact(key)              ? utf8_of(key, entries.back().key)
               : (opts & OPT_NON_STR_KEYS) != 0 ? non_str_key(key, entries.back().key)
                                                 : fail("Dict key must be str");
      if (rc < 0) {
        return -1;
      }
    }
    if (opts & OPT_SORT_KEYS) {
      std::stable_sort(entries.begin(), entries.end(),
                       [](const Entry &a, const Entry &b) { return a.key < b.key; });
    }
    for (size_t j = 0; j < entries.size(); j++) {
      separate(j == 0);
      const std::string &k = entries[j].key;
      char *w = out.reserve(6 * k.size() + 34);
      *w++ = '"';
      w = escape_into_wide(w, k.data(), k.size(), false);
      *w++ = '"';
      out.len = size_t(w - out.buf);
      key_separator();
      if (encode(entries[j].value) < 0) {
        return -1;
      }
    }
    return 0;
  }

#ifdef Py_GIL_DISABLED
  // Free-threaded Python: a dict or list is locked while its items are
  // encoded, and the items are borrowed when that is safe. Taking references
  // instead (a snapshot of the items) is slow on many threads: the records
  // of a list often share their keys and short strings, and the threads then
  // all update the same reference counts. Encoding an item that may lock
  // another object or run Python code can suspend the lock (another thread
  // may then change the container), so such an item is referenced first:
  // anything but an exact int, float, ASCII str, None, True or False.
  static bool borrowable(PyObject *v) {
    PyTypeObject *t = Py_TYPE(v);
    return (t == &PyUnicode_Type && PyUnicode_IS_COMPACT_ASCII(v)) || t == &PyLong_Type ||
           t == &PyFloat_Type || v == Py_None || v == Py_True || v == Py_False;
  }

  // References released when they go out of scope, also when the output
  // buffer throws std::bad_alloc.
  struct Refs {
    PyObject *a, *b;
    ~Refs() {
      Py_XDECREF(a);
      Py_XDECREF(b);
    }
  };

  // The lock is released before std::bad_alloc goes further.
  FSJ_NOINLINE int encode_entries_locked(PyObject *o) {
    int rc = 0;
    bool oom = false;
    Py_BEGIN_CRITICAL_SECTION(o);
    try {
      Py_ssize_t pos = 0;
      PyObject *key, *value;
      bool first = true;
      while (rc == 0 && PyDict_Next(o, &pos, &key, &value)) {
        if (borrowable(key) && borrowable(value)) {
          rc = encode_entry(key, value, first);
        } else {
          Refs r{Py_NewRef(key), Py_NewRef(value)};
          rc = encode_entry(key, value, first);
        }
        first = false;
      }
    } catch (const std::bad_alloc &) {
      oom = true;
    }
    Py_END_CRITICAL_SECTION();
    if (oom) {
      throw std::bad_alloc();
    }
    return rc;
  }

  // A tuple cannot change: its items live as long as it does.
  FSJ_NOINLINE int encode_items_locked(PyObject *o, bool is_list) {
    int rc = 0;
    if (!is_list) {
      for (Py_ssize_t i = 0; rc == 0 && i < PyTuple_GET_SIZE(o); i++) {
        separate(i == 0);
        rc = encode(PyTuple_GET_ITEM(o, i));
      }
      return rc;
    }
    bool oom = false;
    Py_BEGIN_CRITICAL_SECTION(o);
    try {
      for (Py_ssize_t i = 0; rc == 0 && i < PyList_GET_SIZE(o); i++) {
        PyObject *item = PyList_GET_ITEM(o, i);
        separate(i == 0);
        if (borrowable(item)) {
          rc = encode(item);
        } else {
          Refs r{Py_NewRef(item), nullptr};
          rc = encode(item);
        }
      }
    } catch (const std::bad_alloc &) {
      oom = true;
    }
    Py_END_CRITICAL_SECTION();
    if (oom) {
      throw std::bad_alloc();
    }
    return rc;
  }
#endif

  // Dict subclasses as dicts (their items, as stored), as with orjson.
  FSJ_NOINLINE int encode_dict(PyObject *o) {
    if (depth >= ORJSON_MAX_DEPTH) { // empty containers count too
      return fail("Recursion limit reached");
    }
    if (PyDict_GET_SIZE(o) == 0) {
      out.append("{}", 2);
      return 0;
    }
    if (open('{') < 0) {
      return -1;
    }
    if (keys == nullptr) {
      register_thread_cleanup();
      keys = g_thread_parser.encoded_keys = new (std::nothrow) EncodedKey[ENCODED_KEY_CACHE_SIZE];
    }
    int rc = 0;
#ifdef Py_GIL_DISABLED
    if (!(opts & (OPT_NON_STR_KEYS | OPT_SORT_KEYS))) {
      rc = encode_entries_locked(o);
      if (rc == 0) {
        close('}');
      }
      return rc;
    }
#endif
    // Without borrowed (Python code may run, or another thread), a snapshot
    // holds the keys and values.
    PyObject *items = borrowed ? nullptr : PyDict_Items(o);
    if (!borrowed && items == nullptr) {
      return -1;
    }
    if (opts & (OPT_NON_STR_KEYS | OPT_SORT_KEYS)) {
      rc = encode_dict_collected(o, items);
    } else if (items != nullptr) {
      for (Py_ssize_t i = 0; rc == 0 && i < PyList_GET_SIZE(items); i++) {
        PyObject *pair = PyList_GET_ITEM(items, i);
        rc = encode_entry(PyTuple_GET_ITEM(pair, 0), PyTuple_GET_ITEM(pair, 1), i == 0);
      }
    } else {
      Py_ssize_t pos = 0;
      PyObject *key, *value;
      bool first = true;
      while (rc == 0 && PyDict_Next(o, &pos, &key, &value)) {
        rc = encode_entry(key, value, first);
        first = false;
      }
    }
    Py_XDECREF(items);
    if (rc == 0) {
      close('}');
    }
    return rc;
  }

  FSJ_NOINLINE int encode_default(PyObject *o) {
    if (default_fn == nullptr) {
      PyErr_Format(PyExc_TypeError, "Type is not JSON serializable: %s", Py_TYPE(o)->tp_name);
      return -1;
    }
    if (++default_calls > ORJSON_MAX_DEPTH) {
      return fail("default serializer exceeds recursion limit");
    }
    PyObject *r = PyObject_CallOneArg(default_fn, o);
    if (r == nullptr) {
      // TypeError("Type is not JSON serializable: ...") from the exception
      // that default raised, as orjson does.
      PyObject *typ, *cause, *tb;
      PyErr_Fetch(&typ, &cause, &tb);
      PyErr_NormalizeException(&typ, &cause, &tb);
      if (tb != nullptr) {
        PyException_SetTraceback(cause, tb);
      }
      Py_XDECREF(typ);
      Py_XDECREF(tb);
      PyErr_Format(PyExc_TypeError, "Type is not JSON serializable: %s", Py_TYPE(o)->tp_name);
      PyObject *t2, *exc, *tb2;
      PyErr_Fetch(&t2, &exc, &tb2);
      PyErr_NormalizeException(&t2, &exc, &tb2);
      PyException_SetContext(exc, Py_NewRef(cause));
      PyException_SetCause(exc, cause); // steals cause
      PyErr_Restore(t2, exc, tb2);
      return -1;
    }
    int rc = encode(r);
    Py_DECREF(r);
    default_calls--;
    return rc;
  }

  // The common types inline, in the loops over containers; the others in
  // encode_other.
  FSJ_ALWAYS_INLINE int encode(PyObject *o) {
    PyTypeObject *t = Py_TYPE(o);
    if (t == &PyUnicode_Type) {
      return encode_str(o);
    }
    if (t == &PyLong_Type) {
#if PY_VERSION_HEX >= 0x030C0000
      if (PyUnstable_Long_IsCompact(reinterpret_cast<PyLongObject *>(o))) {
        // At most 30 bits: within the 53-bit range of OPT_STRICT_INTEGER.
        append_i64(out, PyUnstable_Long_CompactValue(reinterpret_cast<PyLongObject *>(o)));
        return 0;
      }
#endif
      return encode_int(o);
    }
    if (t == &PyFloat_Type) {
      encode_float(PyFloat_AS_DOUBLE(o));
      return 0;
    }
    if (o == Py_None) {
      memcpy(out.reserve(4), "null", 4);
      out.len += 4;
      return 0;
    }
    if (o == Py_True || o == Py_False) {
      memcpy(out.reserve(5), o == Py_True ? "true " : "false", 5);
      out.len += o == Py_True ? 4 : 5;
      return 0;
    }
    if (t == &PyDict_Type) {
      return encode_dict(o);
    }
    if (t == &PyList_Type || t == &PyTuple_Type) {
      return encode_list(o);
    }
    return encode_other(o);
  }

  // In the order of orjson: subclasses of str, int, list and dict (unless
  // OPT_PASSTHROUGH_SUBCLASS), enums, then default (subclasses of float and
  // tuple too).
  FSJ_NOINLINE int encode_other(PyObject *o) {
    if (!(opts & OPT_PASSTHROUGH_SUBCLASS)) {
      if (PyUnicode_Check(o)) {
        return encode_str(o);
      }
      if (PyLong_Check(o)) {
        return encode_int(o);
      }
      if (PyList_Check(o)) {
        return encode_list(o);
      }
      if (PyDict_Check(o)) {
        return encode_dict(o);
      }
    }
    if (is_enum(o)) {
      if (python_may_run() < 0) {
        return -1;
      }
      PyObject *value = PyObject_GetAttrString(o, "value");
      if (value == nullptr) {
        return -1;
      }
      int rc = encode(value);
      Py_DECREF(value);
      return rc;
    }
    if (default_fn != nullptr && python_may_run() < 0) {
      return -1;
    }
    return encode_default(o);
  }
};

// The flags of option= (None, or an int of orjson's OPT_* flags), as
// orjson.dumps checks them.
bool orjson_options(PyObject *option, unsigned long *opts) {
  *opts = 0;
  if (option == nullptr || option == Py_None) {
    return true;
  }
  if (!PyLong_Check(option)) {
    PyErr_SetString(PyExc_TypeError, "Invalid opts");
    return false;
  }
  long v = PyLong_AsLong(option);
  if ((v == -1 && PyErr_Occurred()) || v < 0 || (unsigned long)v > OPT_ALL) {
    PyErr_Clear();
    PyErr_SetString(PyExc_TypeError, "Invalid opts");
    return false;
  }
  *opts = (unsigned long)v;
  return true;
}

// dumpb(obj, /, default=None, option=None), as orjson.dumps.
PyObject *dumpb(PyObject *, PyObject *const *args, Py_ssize_t nargs, PyObject *kwnames) {
  PyObject *obj = nullptr, *dflt = nullptr, *option = nullptr;
  Py_ssize_t nkw = kwnames ? PyTuple_GET_SIZE(kwnames) : 0;
  if (nargs < 1 || nargs > 3) {
    PyErr_SetString(PyExc_TypeError, "dumpb() takes 1 to 3 positional arguments");
    return nullptr;
  }
  obj = args[0];
  dflt = nargs > 1 ? args[1] : nullptr;
  option = nargs > 2 ? args[2] : nullptr;
  for (Py_ssize_t i = 0; i < nkw; i++) {
    PyObject *name = PyTuple_GET_ITEM(kwnames, i);
    if (PyUnicode_CompareWithASCIIString(name, "default") == 0 && dflt == nullptr) {
      dflt = args[nargs + i];
    } else if (PyUnicode_CompareWithASCIIString(name, "option") == 0 && option == nullptr) {
      option = args[nargs + i];
    } else {
      PyErr_Format(PyExc_TypeError, "dumpb() got an unexpected keyword argument '%U'", name);
      return nullptr;
    }
  }
  OrjsonEncoder e;
  if (dflt != nullptr) {
    // Any object, as orjson: calling one that is not callable (even None)
    // fails, and becomes the __cause__ of the error.
    e.default_fn = dflt;
  }
  if (!orjson_options(option, &e.opts)) {
    return nullptr;
  }
  int rc;
  try {
#ifndef Py_GIL_DISABLED
    e.borrowed = true;
#endif
    rc = e.encode(obj);
    if (rc < 0 && e.restart) {
      e.borrowed = e.restart = false;
      e.out.len = 0;
      e.depth = e.default_calls = 0;
      rc = e.encode(obj);
    }
    if (rc == 0 && (e.opts & OPT_APPEND_NEWLINE)) {
      e.out.push_back('\n');
    }
  } catch (const std::bad_alloc &) {
    return PyErr_NoMemory();
  }
  if (rc < 0) {
    return nullptr;
  }
  return e.out.take_bytes();
}

// dump(obj, fp, **kw): the output of json.dump, written in chunks of about
// DUMP_CHUNK bytes, so that the whole document is never held in memory
// (one string or list item larger than a chunk is written whole).
const size_t DUMP_CHUNK = 64 * 1024;
PyObject *json_dump = nullptr;
PyObject *json_JSONEncoder = nullptr;

// The fallback once some output is written: json's encoder writes the same
// text, so we skip the characters already written and write the rest.
// (Errors leave the partial output in fp, as json.dump does.)
PyObject *dump_rest(PyObject *obj, PyObject *write, PyObject *kwargs, size_t skip) {
  PyObject *empty = PyTuple_New(0);
  if (empty == nullptr) {
    return nullptr;
  }
  // configure accepts cls=None, which JSONEncoder does not take.
  PyObject *kw = kwargs == nullptr ? nullptr : PyDict_Copy(kwargs);
  if (kw != nullptr && PyDict_GetItemString(kw, "cls") != nullptr &&
      PyDict_DelItemString(kw, "cls") < 0) {
    Py_CLEAR(kw);
  }
  PyObject *enc = kwargs != nullptr && kw == nullptr ? nullptr
                                                     : PyObject_Call(json_JSONEncoder, empty, kw);
  Py_XDECREF(kw);
  Py_DECREF(empty);
  if (enc == nullptr) {
    return nullptr;
  }
  PyObject *chunks = PyObject_CallMethod(enc, "iterencode", "O", obj);
  Py_DECREF(enc);
  PyObject *it = chunks == nullptr ? nullptr : PyObject_GetIter(chunks);
  Py_XDECREF(chunks);
  if (it == nullptr) {
    return nullptr;
  }
  PyObject *chunk;
  while ((chunk = PyIter_Next(it)) != nullptr) {
    Py_ssize_t n = PyUnicode_Check(chunk) ? PyUnicode_GET_LENGTH(chunk) : 0;
    PyObject *r = nullptr;
    if (size_t(n) <= skip) {
      skip -= size_t(n);
      r = Py_NewRef(Py_None);
    } else if (skip > 0) {
      PyObject *tail = PyUnicode_Substring(chunk, Py_ssize_t(skip), n);
      skip = 0;
      r = tail == nullptr ? nullptr : PyObject_CallOneArg(write, tail);
      Py_XDECREF(tail);
    } else {
      r = PyObject_CallOneArg(write, chunk);
    }
    Py_DECREF(chunk);
    if (r == nullptr) {
      Py_DECREF(it);
      return nullptr;
    }
    Py_DECREF(r);
  }
  Py_DECREF(it);
  if (PyErr_Occurred()) {
    return nullptr;
  }
  Py_RETURN_NONE;
}

PyObject *dump(PyObject *, PyObject *args, PyObject *kwargs) {
  if (PyTuple_GET_SIZE(args) != 2) {
    PyErr_SetString(PyExc_TypeError, "dump() takes exactly 2 positional arguments (obj, fp)");
    return nullptr;
  }
  PyObject *obj = PyTuple_GET_ITEM(args, 0);
  EncoderT<true> e;
  bool error = false;
  if (!configure(e, kwargs, &error)) {
    return error ? nullptr : PyObject_Call(json_dump, args, kwargs);
  }
  PyObject *write = PyObject_GetAttrString(PyTuple_GET_ITEM(args, 1), "write");
  if (write == nullptr) {
    return nullptr;
  }
  e.write = write;
  e.flush_at = e.flush_limit = DUMP_CHUNK;
  e.str_pieces = true;
  int rc;
  try {
    rc = e.encode(obj);
    if (rc == ENCODE_OK) {
      rc = e.flush();
    }
  } catch (const std::bad_alloc &) {
    Py_DECREF(write);
    return PyErr_NoMemory();
  }
  PyObject *result = nullptr;
  if (rc == ENCODE_OK) {
    result = Py_NewRef(Py_None);
  } else if (rc == ENCODE_FALLBACK) {
    result = e.chars_written == 0 ? PyObject_Call(json_dump, args, kwargs)
                                  : dump_rest(obj, write, kwargs, e.chars_written);
  }
  Py_DECREF(write);
  return result;
}

// ---------------------------------------------------------------------------
// Files: load(fp), load_file(path), parse_file(path).
// ---------------------------------------------------------------------------
PyObject *io_open = nullptr;

// The bytes of the file at path.
PyObject *read_file(PyObject *path) {
  PyObject *f = PyObject_CallFunction(io_open, "Os", path, "rb");
  if (f == nullptr) {
    return nullptr;
  }
  PyObject *data = PyObject_CallMethod(f, "read", nullptr);
  PyObject *r = PyObject_CallMethod(f, "close", nullptr);
  Py_DECREF(f);
  if (r == nullptr) {
    Py_XDECREF(data);
    return nullptr;
  }
  Py_DECREF(r);
  return data;
}

// Parses data, a new reference (or nullptr after an error), and releases it.
template <PyObject *(*Parse)(const char *, size_t, PyObject *)>
PyObject *parse_and_release(PyObject *data) {
  if (data == nullptr) {
    return nullptr;
  }
  PyObject *r = with_input<Parse>(data);
  Py_DECREF(data);
  return r;
}

PyObject *load(PyObject *, PyObject *const *args, Py_ssize_t nargs, PyObject *kwnames) {
  LoadOptions o;
  if (!take_options("load", nargs, args, kwnames, o)) {
    return nullptr;
  }
  return parse_with_options(PyObject_CallMethod(args[0], "read", nullptr), o);
}

PyObject *load_file(PyObject *, PyObject *const *args, Py_ssize_t nargs, PyObject *kwnames) {
  LoadOptions o;
  if (!take_options("load_file", nargs, args, kwnames, o)) {
    return nullptr;
  }
  return parse_with_options(read_file(args[0]), o);
}

PyObject *parse_file(PyObject *, PyObject *path) {
  return parse_and_release<parse_lazy_buffer>(read_file(path));
}

// ---------------------------------------------------------------------------
// Streams: loads_many(data) and parse_many(data) iterate over the documents
// of a buffer: whitespace-separated documents (including NDJSON / JSON
// Lines), one document per line, RFC 7464 sequences, comma-separated
// documents, or the elements of one array.
// ---------------------------------------------------------------------------
using simdjson::dom::document_stream;

PyTypeObject *StreamType = nullptr;
PyObject *json_raw_decode = nullptr; // json._default_decoder.raw_decode
// raw_decode of a json decoder that keeps the first value of a repeated key,
// as fields= and where= read them (see _first_keys).
PyObject *json_first_raw_decode = nullptr;

struct StreamObject {
  PyObject_HEAD
  PyObject *source;               // the input object
  simdjson::padded_string *copy;  // padded copy of the input, if needed
  const char *buf;
  size_t len;
  size_t batch_size;
  simdjson::stream_format format;
  bool lazy;
  bool done;
  bool running; // in stream_next: the user's code (type=) may call next again
  bool active;     // a simdjson stream is running from `base`
  size_t base;     // offset of the running stream in buf
  size_t last_end; // offset just past the last document returned
  size_t prefix;   // bytes that parse_many skips at the start (see make_stream)
  size_t open;     // array format: offsets of the outer '[' and ']'
  size_t close;
  PyObject *text;  // the input as str, built on the error path
  size_t text_len; // bytes of buf that `text` covers (len, or more for a chunk)
  bool no_fallback;   // a chunk of a parallel run: do not call json (see run_chunk)
  bool need_fallback; // set instead of calling json, with no_fallback
  bool borrowed_parser; // p is this thread's chunk parser (not deleted)
  Fields *fields;       // fields=: the values at these pointers, not the documents
  bool owns_fields;     // false in the chunks of a parallel run
  bool on_demand;       // fields= read with On-Demand (see od_next), until a switch
  bool chunk;           // a chunk of a parallel run
  bool zstd_frames;     // buf is still zstd: run_stream reads it in blocks, or inflates it
  bool count_only;      // count_many: a document is True, not built (see stream_value)
  // A window of a larger input (see _many_source): a last document that the
  // window cuts short ends the stream (stopped), to be read with the next.
  bool partial;
  bool stopped;
  Filter *where;        // where=: the documents that satisfy it (owned as fields)
  struct OnDemand *od;  // the On-Demand stream, once started
  PyObject *plan;       // type=: the capsule of the type's plan (owned by the whole stream)
  parser *p;
  document_stream *stream;
  document_stream::iterator it;
};

inline bool json_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Offset of the first byte at or after `at` that is neither white space nor
// a separator of the stream format, nor the prefix that simdjson skips (a
// byte order mark and, for the array format, the opening '['). For the array
// format, the closing ']' is a separator too, but no other bracket.
size_t skip_separators(const StreamObject *s, size_t at) {
  using simdjson::stream_format;
  if (at < s->prefix) {
    at = s->prefix;
  }
  for (; at < s->len; at++) {
    char c = s->buf[at];
    bool sep = json_space(c) ||
               (s->format == stream_format::json_sequence && c == '\x1e') ||
               ((s->format == stream_format::comma_delimited ||
                 s->format == stream_format::comma_delimited_array) && c == ',') ||
               at == s->close;
    if (!sep) {
      break;
    }
  }
  return at;
}

// Number of code points in the UTF-8 bytes [0, n).
Py_ssize_t char_index(const char *s, size_t n) {
  Py_ssize_t count = 0;
  for (size_t i = 0; i < n; i++) {
    count += (uint8_t(s[i]) & 0xC0) != 0x80;
  }
  return count;
}

// Byte offset of the code point that follows `chars` code points from
// byte offset `from`.
size_t byte_offset(const char *s, size_t len, size_t from, Py_ssize_t chars) {
  size_t i = from;
  while (chars > 0 && i < len) {
    i++;
    while (i < len && (uint8_t(s[i]) & 0xC0) == 0x80) {
      i++;
    }
    chars--;
  }
  return i;
}

PyObject *stream_text(StreamObject *s) {
  if (s->text == nullptr) {
    s->text = PyUnicode_Check(s->source)
                  ? Py_NewRef(s->source)
                  : PyUnicode_DecodeUTF8(s->buf, Py_ssize_t(s->text_len), nullptr);
  }
  return s->text;
}

// Raises JSONDecodeError at byte offset pos of the input.
void stream_error(StreamObject *s, const char *msg, size_t pos) {
  PyObject *text = stream_text(s);
  if (text == nullptr) {
    return;
  }
  PyObject *exc = PyObject_CallFunction(JSONDecodeError, "sOn", msg, text,
                                        char_index(s->buf, pos));
  if (exc != nullptr) {
    PyErr_SetObject(JSONDecodeError, exc);
    Py_DECREF(exc);
  }
}

bool stream_start(StreamObject *s, size_t at) {
  delete s->stream;
  s->stream = new (std::nothrow) document_stream();
  if (s->stream == nullptr) {
    PyErr_NoMemory();
    return false;
  }
  // The first start parses the whole input in its format. A restart (after a
  // document that json decoded, or with larger batches) begins after a
  // document: comma-separated documents restart at the next one, and the
  // rest of an array is parsed as comma-separated documents before its ']'.
  using simdjson::stream_format;
  stream_format fmt = s->format;
  size_t end = s->len;
  if (at > 0) {
    if (fmt == stream_format::comma_delimited_array) {
      fmt = stream_format::comma_delimited;
      end = s->close < s->len ? s->close : s->len;
    }
    if (fmt == stream_format::comma_delimited) {
      at = skip_separators(s, at);
    }
  }
  auto r = s->p->parse_many(reinterpret_cast<const uint8_t *>(s->buf) + at,
                            at < end ? end - at : 0, s->batch_size, fmt);
  simdjson::error_code err = std::move(r).get(*s->stream);
  if (err) {
    stream_error(s, simdjson::error_message(err), at);
    return false;
  }
  s->it = s->stream->begin();
  // At 0, offsets are relative to what follows the prefix.
  s->base = at == 0 ? s->prefix : at;
  s->active = true;
  return true;
}

// A copy of the parser's current document, in one block from PyMem_Malloc
// (on an attached thread): the document, then its tape, then its strings.
// Streams on several threads make many of them at once, and the calling
// thread frees them later: with glibc's malloc, the threads' heaps grew and
// shrank at every call, and the system calls doing it are serialized.
// PyMem_Malloc is mimalloc on free-threaded builds, without this problem.
// The document's buffers come from in_block, which hands out parts of the
// block and frees nothing: free_copy then frees the block.
thread_local char *in_block_next = nullptr;
void *in_block_allocate(void *, size_t size) noexcept {
  void *p = in_block_next;
  in_block_next += size;
  return p;
}
void in_block_deallocate(void *, void *, size_t) noexcept {}
const simdjson::buffer_allocator in_block = {in_block_allocate, in_block_deallocate, nullptr};

document *copy_document(const document &src) {
  const uint64_t *tape = src.tape.get();
  // The root entry holds the index just past the last tape entry.
  size_t n = size_t(tape[0] & simdjson::internal::JSON_VALUE_MASK);
  size_t strings = 0;
  for (size_t i = 0; i < n; i++) {
    uint8_t type = uint8_t(tape[i] >> 56);
    if (type == '"' || type == 'Z') {
      size_t idx = size_t(tape[i] & simdjson::internal::JSON_VALUE_MASK);
      uint32_t l;
      memcpy(&l, src.string_buf.get() + idx, sizeof(l));
      strings = std::max(strings, idx + sizeof(uint32_t) + l + 1);
    } else if (type == 'l' || type == 'u' || type == 'd') {
      i++;
    }
  }
  size_t head = (sizeof(document) + 63) & ~size_t(63);
  size_t tape_bytes = n * sizeof(uint64_t);
  char *block = static_cast<char *>(
      PyMem_Malloc(head + tape_bytes + strings + simdjson::SIMDJSON_PADDING));
  if (block == nullptr) {
    return nullptr;
  }
  document *d = new (block) document();
  in_block_next = block + head;
  (void)d->tape.allocate(n, &in_block); // cannot fail
  (void)d->string_buf.allocate(strings + simdjson::SIMDJSON_PADDING, &in_block);
  uint8_t *str = d->string_buf.get();
  memcpy(d->tape.get(), tape, tape_bytes);
  memcpy(str, src.string_buf.get(), strings);
  memset(str + strings, 0, simdjson::SIMDJSON_PADDING);
  return d;
}

void free_copy(document *d) {
  d->~document(); // in_block frees nothing
  PyMem_Free(d);
}

PyObject *stream_value(StreamObject *s) {
  if (s->count_only) {
    Py_RETURN_TRUE;
  }
  if (s->fields != nullptr) {
    return extract_fields_gc_paused(s->p->doc, *s->fields);
  }
  if (s->plan != nullptr) {
    return typed_build(s->p->doc, s->plan);
  }
  if (!s->lazy) {
    return build_with_gc_paused(s->p->doc, 1);
  }
  document *d = copy_document(s->p->doc);
  return d == nullptr ? PyErr_NoMemory() : view_of(d, true);
}

// Returned by stream_fallback for a document that where= leaves out; never
// leaves stream_next_locked.
char skipped_tag;
PyObject *const kSkipped = reinterpret_cast<PyObject *>(&skipped_tag);

// simdjson rejected the document after last_end. json decides, as in loads:
// return the value it accepts and resume after it, or raise its error (or
// kSkipped, for a document that where= leaves out).
PyObject *stream_fallback(StreamObject *s) {
  size_t at = skip_separators(s, s->last_end);
  PyObject *text = stream_text(s);
  if (text == nullptr) {
    return nullptr;
  }
  Py_ssize_t start = char_index(s->buf, at);
  PyObject *r = PyObject_CallFunction(json_raw_decode, "On", text, start);
  if (r == nullptr) {
    reraise_decode_error(); // as in loads
    return nullptr;
  }
  PyObject *value = Py_NewRef(PyTuple_GET_ITEM(r, 0));
  Py_ssize_t end = PyLong_AsSsize_t(PyTuple_GET_ITEM(r, 1));
  Py_DECREF(r);
  if (end < 0) {
    Py_DECREF(value);
    return nullptr;
  }
  s->last_end = byte_offset(s->buf, s->len, at, end - start);
  // Between documents, the formats other than white space need their
  // separator: json decoded one document, not the separator after it.
  using simdjson::stream_format;
  size_t next = s->last_end;
  while (next < s->len && json_space(s->buf[next])) {
    next++;
  }
  char sep = s->format == stream_format::json_sequence ? '\x1e'
             : s->format == stream_format::comma_delimited ||
                     s->format == stream_format::comma_delimited_array
                 ? ','
                 : 0;
  if (sep != 0 && next < s->len && next != s->close && s->buf[next] != sep) {
    Py_DECREF(value);
    stream_error(s, sep == ',' ? "Expecting ',' delimiter" : "Expecting record separator", next);
    return nullptr;
  }
  s->active = false; // resume with simdjson after this document
  PyObject *keyed = nullptr; // where= and fields=: the first of repeated keys
  if (s->where != nullptr || s->fields != nullptr) {
    PyObject *k = PyObject_CallFunction(json_first_raw_decode, "On", text, start);
    if (k == nullptr) {
      Py_DECREF(value);
      reraise_decode_error();
      return nullptr;
    }
    keyed = Py_NewRef(PyTuple_GET_ITEM(k, 0));
    Py_DECREF(k);
  }
  if (s->where != nullptr) {
    int m = where_match_py(keyed, *s->where);
    if (m <= 0) {
      Py_DECREF(value);
      Py_DECREF(keyed);
      return m < 0 ? nullptr : kSkipped;
    }
  }
  if (s->count_only) {
    Py_XDECREF(keyed);
    return value;
  }
  if (s->fields != nullptr) {
    PyObject *v = extract_fields_py(keyed, *s->fields);
    Py_DECREF(value);
    Py_DECREF(keyed);
    return v;
  }
  Py_XDECREF(keyed);
  if (s->plan != nullptr) {
    PyObject *v = typed_convert(value, s->plan);
    Py_DECREF(value);
    return v;
  }
  // As with parse(), a document that only json accepts is returned as plain
  // Python objects.
  return value;
}

// In a chunk of a parallel run, json is not called: the run continues in one
// thread from there, where json decides as it does without threads.
// Whether the document at `at` (after separators) is cut short by the end
// of the buffer: an object, array or string that does not close before
// len, or a number or literal that reaches len. A document that closes is
// complete, valid or not.
bool incomplete_tail(const char *buf, size_t at, size_t len) {
  if (at >= len) {
    return false;
  }
  char c = buf[at];
  if (c != '{' && c != '[' && c != '"') {
    for (size_t i = at; i < len; i++) {
      char d = buf[i];
      if (json_space(d) || d == '{' || d == '[' || d == '"' || d == ',' || d == ']' ||
          d == '}') {
        return false;
      }
    }
    return true;
  }
  size_t depth = 0;
  bool in_string = false;
  for (size_t i = at; i < len; i++) {
    char d = buf[i];
    if (in_string) {
      if (d == '\\') {
        i++;
      } else if (d == '"') {
        in_string = false;
        if (depth == 0) {
          return false; // a string document
        }
      }
    } else if (d == '"') {
      in_string = true;
    } else if (d == '{' || d == '[') {
      depth++;
    } else if (d == '}' || d == ']') {
      if (depth <= 1) {
        return false;
      }
      depth--;
    }
  }
  return true;
}

PyObject *stream_fallback_or_stop(StreamObject *s) {
  if (s->no_fallback) {
    s->need_fallback = true;
    return nullptr;
  }
  if (s->partial && incomplete_tail(s->buf, skip_separators(s, s->last_end), s->len)) {
    s->stopped = true; // the next window has the rest
    return nullptr;
  }
  return stream_fallback(s);
}

// --- fields= with On-Demand ---------------------------------------------------
// With fields=, the documents are read with simdjson's On-Demand API: only
// the keys on the way to the pointers and the values found there are read,
// the rest of each document is skipped (and not validated). Any error, or
// anything this path does not handle (a big integer, a document larger than
// a batch, an incomplete last document), switches the stream to the DOM path
// from the document where it happened: that path then decides as before
// (json's fallback, JSONDecodeError).
namespace sjod = simdjson::ondemand;

struct OnDemand {
  sjod::parser *p = nullptr;
  bool borrowed = false; // p is this thread's od_chunk_parser
  sjod::document_stream stream;
  sjod::document_stream::iterator it;
  size_t base = 0;     // offset of the stream in buf
  bool active = false; // stream runs
};

void od_free(StreamObject *s) {
  OnDemand *o = s->od;
  if (o == nullptr) {
    return;
  }
  sjod::parser *p = o->p;
  bool borrowed = o->borrowed;
  delete o; // the stream first: it refers to the parser
  if (borrowed) {
    g_thread_parser.od_chunk_parser_busy = false;
  } else {
    delete p;
  }
  s->od = nullptr;
}

struct OdWalk {
  PyObject **out;     // a new reference per field found
  bool py_error = false;
  // where=: res[k] for clause k: 0 if its value is missing, else 1 + whether
  // its conditions hold. The ends of the tree from nfields are clauses.
  const Filter *where = nullptr;
  uint8_t *res = nullptr;
};

// An object or array at a pointer: built by the DOM from its text, as the
// DOM path would have built it.
PyObject *od_build_text(std::string_view text) {
  parser *&p = g_thread_parser.snippet_parser;
  if (p == nullptr) {
    register_thread_cleanup();
    p = new (std::nothrow) parser();
    if (p == nullptr) {
      return PyErr_NoMemory();
    }
    p->number_as_string(true);
  }
  // The text is inside the stream's input, which is padded.
  simdjson::dom::element e;
  if (p->parse(reinterpret_cast<const uint8_t *>(text.data()), text.size(), false).get(e)) {
    return nullptr; // without an exception: the caller switches to the DOM path
  }
  return build_with_gc_paused(p->doc, 1);
}

// The value at a pointer, or nullptr: with an exception (w.py_error), or
// without one, for the DOM path to decide.
PyObject *od_value(sjod::value v, OdWalk &w) {
  sjod::json_type t;
  if (v.type().get(t)) {
    return nullptr;
  }
  PyObject *r = nullptr;
  switch (t) {
  case sjod::json_type::string: {
    std::string_view str;
    if (v.get_string().get(str)) {
      return nullptr;
    }
    r = make_value_str(g_thread_parser.value_cache, str.data(), str.size());
    break;
  }
  case sjod::json_type::number: {
    sjod::number n;
    if (v.get_number().get(n)) {
      return nullptr; // a big integer, among others
    }
    switch (n.get_number_type()) {
    case sjod::number_type::signed_integer:
      r = PyLong_FromLongLong(n.get_int64());
      break;
    case sjod::number_type::unsigned_integer:
      r = PyLong_FromUnsignedLongLong(n.get_uint64());
      break;
    case sjod::number_type::floating_point_number:
      r = PyFloat_FromDouble(n.get_double());
      break;
    default:
      return nullptr;
    }
    break;
  }
  case sjod::json_type::boolean: {
    bool b;
    if (v.get_bool().get(b)) {
      return nullptr;
    }
    r = Py_NewRef(b ? Py_True : Py_False);
    break;
  }
  case sjod::json_type::null: {
    bool is_null;
    if (v.is_null().get(is_null) || !is_null) {
      return nullptr;
    }
    r = Py_NewRef(Py_None);
    break;
  }
  default: { // object or array
    std::string_view text;
    if (v.raw_json().get(text)) {
      return nullptr;
    }
    r = od_build_text(text);
    break;
  }
  }
  if (r == nullptr && PyErr_Occurred()) {
    w.py_error = true;
  }
  return r;
}

// The value v read for the clauses of where= (*x), and as a Python object
// if `py`; false for the DOM path to decide (w.py_error with an exception).
bool od_read(sjod::value v, WhereRead *x, bool py, PyObject **r, OdWalk &w) {
  sjod::json_type t;
  if (v.type().get(t)) {
    return false;
  }
  switch (t) {
  case sjod::json_type::string: {
    std::string_view str;
    if (v.get_string().get(str)) {
      return false;
    }
    x->k = 's';
    x->s = str.data();
    x->len = str.size();
    if (py) {
      *r = make_value_str(g_thread_parser.value_cache, str.data(), str.size());
    }
    break;
  }
  case sjod::json_type::number: {
    sjod::number n;
    if (v.get_number().get(n)) {
      return false; // a big integer, among others
    }
    switch (n.get_number_type()) {
    case sjod::number_type::signed_integer:
      x->k = 'l';
      x->i = n.get_int64();
      *r = py ? PyLong_FromLongLong(x->i) : nullptr;
      break;
    case sjod::number_type::unsigned_integer:
      x->k = 'u';
      x->u = n.get_uint64();
      *r = py ? PyLong_FromUnsignedLongLong(x->u) : nullptr;
      break;
    case sjod::number_type::floating_point_number:
      x->k = 'd';
      x->d = n.get_double();
      *r = py ? PyFloat_FromDouble(x->d) : nullptr;
      break;
    default:
      return false;
    }
    break;
  }
  case sjod::json_type::boolean:
    if (v.get_bool().get(x->b)) {
      return false;
    }
    x->k = 'b';
    *r = py ? Py_NewRef(x->b ? Py_True : Py_False) : nullptr;
    break;
  case sjod::json_type::null: {
    bool is_null;
    if (v.is_null().get(is_null) || !is_null) {
      return false;
    }
    x->k = 'n';
    *r = py ? Py_NewRef(Py_None) : nullptr;
    break;
  }
  default: { // object or array: skipped by the walk, unless a field wants it
    x->k = 'c';
    if (py) {
      std::string_view text;
      if (v.raw_json().get(text)) {
        return false;
      }
      *r = od_build_text(text);
    }
    break;
  }
  }
  if (py && *r == nullptr) {
    w.py_error = PyErr_Occurred() != nullptr;
    return false;
  }
  return true;
}

// Stores the value v of the fields that end at `node`, and the result of
// the clauses that end there.
bool od_found(sjod::value v, const FieldNode &node, OdWalk &w) {
  size_t nfields = w.where != nullptr ? w.where->nfields : SIZE_MAX;
  bool clauses = false, py = false;
  for (size_t e : node.ends) {
    (e < nfields ? py : clauses) = true;
  }
  if (!clauses) {
    PyObject *r = od_value(v, w);
    if (r == nullptr) {
      return false;
    }
    for (size_t k = 0; k < node.ends.size(); k++) {
      w.out[node.ends[k]] = k == 0 ? r : Py_NewRef(r);
    }
    return true;
  }
  WhereRead x;
  PyObject *r = nullptr;
  if (!od_read(v, &x, py, &r, w)) {
    return false;
  }
  for (size_t e : node.ends) {
    if (e < nfields) {
      w.out[e] = r != nullptr && w.out[e] == nullptr ? Py_NewRef(r) : w.out[e];
    } else {
      w.res[e - nfields] = 1 + clause_holds(&x, *w.where->clauses[e - nfields]);
    }
  }
  Py_XDECREF(r);
  return true;
}

template <typename V> bool od_walk(V &&v, const FieldNode &node, OdWalk &w, bool root);

// Visits the kid of `node` reached by the value v.
inline bool od_step(sjod::value v, const FieldNode &kid, OdWalk &w) {
  return kid.ends.empty() ? od_walk(v, kid, w, false) : od_found(v, kid, w);
}

// A scalar that the walk reaches (a document, or a step of a pointer):
// read, so that an invalid one goes to the DOM path. type() only looks at
// its first byte.
template <typename V> bool od_check_scalar(V &&v, sjod::json_type t) {
  switch (t) {
  case sjod::json_type::string: {
    std::string_view str;
    return !v.get_string().get(str);
  }
  case sjod::json_type::number: {
    sjod::number n;
    return !v.get_number().get(n);
  }
  case sjod::json_type::boolean: {
    bool b;
    return !v.get_bool().get(b);
  }
  case sjod::json_type::null: {
    bool is_null;
    return !v.is_null().get(is_null) && is_null;
  }
  default:
    return false;
  }
}

// Walks the value v (a document or a value) towards the kids of `node`. A
// key that appears twice: its first occurrence, as on the DOM path. The
// document itself (root) is read to its end: its own structure (closing
// bracket, separators, completeness) is checked, so that a malformed or
// incomplete document cannot move where the next one starts. The values
// that no pointer reaches are skipped without being checked.
template <typename V> bool od_walk(V &&v, const FieldNode &node, OdWalk &w, bool root) {
  sjod::json_type t;
  if (v.type().get(t)) {
    return false;
  }
  if (t != sjod::json_type::object && t != sjod::json_type::array) {
    return od_check_scalar(v, t);
  }
  size_t n = node.kids.size();
  bool small[64];
  std::vector<bool> big;
  if (n > 64) {
    big.assign(n, false);
  } else {
    std::fill(small, small + n, false);
  }
  auto taken = [&](size_t k) { return n > 64 ? bool(big[k]) : small[k]; };
  auto take = [&](size_t k) {
    if (n > 64) {
      big[k] = true;
    } else {
      small[k] = true;
    }
  };
  if (t == sjod::json_type::object) {
    sjod::object o;
    if (v.get_object().get(o)) {
      return false;
    }
    size_t left = n;
    for (auto item : o) {
      sjod::field f;
      if (std::move(item).get(f)) {
        return false;
      }
      std::string_view key = f.escaped_key();
      if (key.find('\\') != std::string_view::npos && f.unescaped_key().get(key)) {
        return false;
      }
      for (size_t k = 0; k < n; k++) {
        if (!taken(k) && node.kids[k].key == key) {
          take(k);
          if (!od_step(f.value(), node.kids[k], w)) {
            return false;
          }
          left--;
          break;
        }
      }
      if (left == 0 && !root) {
        break; // the rest of the object is skipped
      }
    }
  } else if (t == sjod::json_type::array && (node.index_kids > 0 || root)) {
    sjod::array a;
    if (v.get_array().get(a)) {
      return false;
    }
    size_t left = node.index_kids;
    size_t i = 0;
    for (auto item : a) {
      sjod::value e;
      if (std::move(item).get(e)) {
        return false;
      }
      for (size_t k = 0; k < n; k++) {
        if (node.kids[k].index == i && !taken(k)) {
          take(k);
          if (!od_step(e, node.kids[k], w)) {
            return false;
          }
          left--;
          break;
        }
      }
      i++;
      if (left == 0 && !root) {
        break;
      }
    }
  }
  return true;
}

enum class OdStep { value, end, error, dom };

// The fields of the next document (*out), the end, a Python error, or dom:
// continue on the DOM path from last_end.
OdStep od_next(StreamObject *s, PyObject **out) {
  if (s->od == nullptr) {
    s->od = new (std::nothrow) OnDemand();
    if (s->od == nullptr) {
      return OdStep::dom;
    }
    if (s->chunk && !g_thread_parser.od_chunk_parser_busy) {
      if (g_thread_parser.od_chunk_parser == nullptr) {
        register_thread_cleanup();
        g_thread_parser.od_chunk_parser = new (std::nothrow) sjod::parser();
      }
      if (g_thread_parser.od_chunk_parser != nullptr) {
        s->od->p = g_thread_parser.od_chunk_parser;
        s->od->borrowed = g_thread_parser.od_chunk_parser_busy = true;
      }
    }
    if (s->od->p == nullptr) {
      s->od->p = new (std::nothrow) sjod::parser();
      if (s->od->p == nullptr) {
        return OdStep::dom;
      }
    }
#ifdef SIMDJSON_THREADS_ENABLED
    s->od->p->threaded = !s->chunk;
#endif
  }
  OnDemand &o = *s->od;
  if (!o.active) {
    size_t at = skip_separators(s, s->last_end);
    if (at >= s->len) {
      return OdStep::end;
    }
    if (o.p->iterate_many(s->buf + at, s->len - at, s->batch_size).get(o.stream)) {
      return OdStep::dom;
    }
    o.it = o.stream.begin();
    o.base = at;
    o.active = true;
  }
  static const FieldNode no_fields;
  const Filter *where = s->where;
  const FieldNode &root = where != nullptr      ? where->od_root
                          : s->fields != nullptr ? s->fields->root
                                                 : no_fields;
  size_t n = s->fields != nullptr ? s->fields->paths.size() : 0;
  size_t nc = where != nullptr ? where->clauses.size() : 0;
  uint8_t res_stack[64];
  std::vector<uint8_t> res_heap;
  uint8_t *res = res_stack;
  if (nc > 64) {
    res_heap.resize(nc);
    res = res_heap.data();
  }
  for (;;) {
    if (!(o.it != o.stream.end())) {
      // An incomplete last document: the DOM path reports it.
      return o.stream.truncated_bytes() > 0 ? OdStep::dom : OdStep::end;
    }
    sjod::document_reference doc;
    if ((*o.it).get(doc)) {
      return OdStep::dom;
    }
    std::fill(out, out + n, nullptr);
    std::fill(res, res + nc, uint8_t(0));
    OdWalk w{out};
    w.where = where;
    w.res = res;
#ifndef Py_GIL_DISABLED
    int gc_was_enabled = n > 0 ? PyGC_Disable() : 0;
#endif
    bool ok = od_walk(doc, root, w, true);
#ifndef Py_GIL_DISABLED
    if (gc_was_enabled) {
      PyGC_Enable();
    }
#endif
    bool keep = ok;
    if (ok && where != nullptr) {
      keep = false;
      size_t k = 0;
      for (const auto &all : where->any) {
        bool holds_all = true;
        for (const WhereClause &c : all) {
          uint8_t r = res[k++];
          if (holds_all && (r == 0 ? !clause_holds(nullptr, c) : r == 1)) {
            holds_all = false;
          }
        }
        keep = keep || holds_all;
      }
    }
    if (!keep) {
      for (size_t k = 0; k < n; k++) {
        Py_CLEAR(out[k]);
      }
      if (!ok) {
        return w.py_error ? OdStep::error : OdStep::dom;
      }
    }
    ++o.it;
    // last_end: where the next document starts (only separators before it).
    s->last_end = o.it != o.stream.end() ? o.base + o.it.current_index()
                                         : s->len - o.stream.truncated_bytes();
    if (keep) {
      return OdStep::value;
    }
  }
}

// The next document read with On-Demand, as stream_value builds it; or
// nullptr with *dom set: continue on the DOM path.
PyObject *od_stream_next(StreamObject *s, bool *dom) {
  size_t n = s->fields != nullptr ? s->fields->paths.size() : 0;
  PyObject *stack[16];
  std::vector<PyObject *> heap;
  PyObject **out = stack;
  if (n > 16) {
    heap.resize(n);
    out = heap.data();
  }
  switch (od_next(s, out)) {
  case OdStep::end:
    return nullptr;
  case OdStep::error:
    return nullptr;
  case OdStep::dom:
    s->on_demand = false;
    od_free(s);
    *dom = true;
    return nullptr;
  case OdStep::value:
    break;
  }
  if (s->count_only) {
    for (size_t k = 0; k < n; k++) {
      Py_XDECREF(out[k]);
    }
    Py_RETURN_TRUE;
  }
  const Fields &f = *s->fields;
  for (size_t k = 0; k < n; k++) {
    if (out[k] == nullptr) {
      out[k] = Py_NewRef(f.dflt);
    }
  }
  if (f.single) {
    return out[0];
  }
  PyObject *tuple = PyTuple_New(Py_ssize_t(n));
  if (tuple == nullptr) {
    for (size_t k = 0; k < n; k++) {
      Py_DECREF(out[k]);
    }
    return nullptr;
  }
  for (size_t k = 0; k < n; k++) {
    PyTuple_SET_ITEM(tuple, Py_ssize_t(k), out[k]);
  }
  return tuple;
}

// The next document, or nullptr at the end or after an error.
PyObject *stream_next_locked(StreamObject *s) {
  if (s->on_demand && !s->active) {
    bool dom = false;
    PyObject *v = od_stream_next(s, &dom);
    if (!dom) {
      return v;
    }
  }
  for (;;) {
    if (!s->active) {
      if (skip_separators(s, s->last_end) >= s->len) {
        return nullptr;
      }
      if (!stream_start(s, s->last_end)) {
        return nullptr;
      }
    }
    if (!(s->it != s->stream->end())) {
      // Anything but separators after the last document is an incomplete
      // document: let json report it.
      if (skip_separators(s, s->last_end) >= s->len) {
        return nullptr;
      }
      PyObject *v = stream_fallback_or_stop(s);
      if (v == kSkipped) {
        continue;
      }
      return v;
    }
    simdjson::dom::element el;
    simdjson::error_code err = (*s->it).get(el);
    if (!err) {
      size_t end = s->base + s->it.current_index() + s->it.source().size();
      if (s->where != nullptr && !where_match(s->p->doc, *s->where)) {
        s->last_end = end;
        ++s->it;
        continue;
      }
      PyObject *v = stream_value(s);
      if (v != nullptr) {
        s->last_end = end;
        ++s->it;
      }
      return v;
    }
    if (err == simdjson::CAPACITY && s->batch_size < s->len) {
      // A document larger than the batch: restart there with larger batches.
      s->batch_size = std::min(s->len, s->batch_size * 4);
      s->active = false;
      continue;
    }
    PyObject *v = stream_fallback_or_stop(s);
    if (v == kSkipped) {
      continue;
    }
    return v;
  }
}

PyObject *stream_next(PyObject *self) {
  StreamObject *s = reinterpret_cast<StreamObject *>(self);
  PyObject *r = nullptr;
  Py_BEGIN_CRITICAL_SECTION(self);
  if (s->running) {
    // From __post_init__ (or the like) while this stream builds a document.
    PyErr_SetString(PyExc_RuntimeError, "stream already executing");
  } else if (!s->done) {
    s->running = true;
    r = stream_next_locked(s);
    s->running = false;
    s->done = r == nullptr; // the end, or an error: the stream is over
  }
  Py_END_CRITICAL_SECTION();
  return r;
}

void stream_dealloc(PyObject *self) {
  StreamObject *s = reinterpret_cast<StreamObject *>(self);
  PyTypeObject *tp = Py_TYPE(self);
  s->it.~iterator();
  delete s->stream;
  od_free(s);
  if (s->borrowed_parser) {
    g_thread_parser.chunk_parser_busy = false;
  } else {
    delete s->p;
  }
  if (s->owns_fields) {
    delete s->fields;
    delete s->where;
    Py_XDECREF(s->plan);
  }
  delete s->copy;
  Py_XDECREF(s->source);
  Py_XDECREF(s->text);
  PyObject_Free(self);
  Py_DECREF(tp);
}

PyType_Slot stream_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void *>(stream_dealloc)},
    {Py_tp_iter, reinterpret_cast<void *>(PyObject_SelfIter)},
    {Py_tp_iternext, reinterpret_cast<void *>(stream_next)},
    {0, nullptr},
};

PyType_Spec stream_spec = {
    "fastsimdjson._Stream", sizeof(StreamObject), 0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION, stream_slots,
};

// The object under the read-only memoryview mv cannot change: bytes, or an
// mmap that refuses a writable buffer (opened with ACCESS_READ). A read-only
// view says nothing of its exporter: memoryview(bytearray).toreadonly(), or a
// read-only view of a writable mmap, can still be written through another
// reference, while simdjson reads the buffer from another thread.
bool immutable_exporter(PyObject *mv) {
  const Py_buffer *b = PyMemoryView_GET_BUFFER(mv);
  PyObject *obj = b->obj;
  if (!b->readonly || obj == nullptr || !PyBuffer_IsContiguous(b, 'C')) {
    return false;
  }
  if (PyBytes_CheckExact(obj)) {
    return true;
  }
  if (strcmp(Py_TYPE(obj)->tp_name, "mmap.mmap") != 0) {
    return false;
  }
  Py_buffer w;
  if (PyObject_GetBuffer(obj, &w, PyBUF_WRITABLE) == 0) {
    PyBuffer_Release(&w);
    return false;
  }
  PyErr_Clear();
  return true;
}

// A reference that is released when it goes out of scope (with the GIL).
struct OwnedRef {
  PyObject *p = nullptr;
  OwnedRef() = default;
  OwnedRef(const OwnedRef &) = delete;
  OwnedRef &operator=(const OwnedRef &) = delete;
  ~OwnedRef() { Py_XDECREF(p); }
};

// Sets the text of the stream s (whose source holds it), padded if needed;
// false with MemoryError.
bool stream_set_input(StreamObject *s, const char *buf, size_t len) {
  if (needs_unpadded(buf, len)) {
    s->copy = new (std::nothrow) simdjson::padded_string(buf, len);
    if (s->copy == nullptr) {
      PyErr_NoMemory();
      return false;
    }
    buf = s->copy->data();
  }
  s->buf = buf;
  s->len = s->text_len = len;
  // parse_many skips a UTF-8 byte order mark and, for the array format,
  // white space and the opening '['; the offsets it reports start after.
  size_t i = s->len >= 3 && memcmp(buf, "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;
  s->open = s->close = size_t(-1);
  if (s->format == simdjson::stream_format::comma_delimited_array) {
    while (i < s->len && json_space(buf[i])) {
      i++;
    }
    size_t j = s->len;
    while (j > i && json_space(buf[j - 1])) {
      j--;
    }
    if (i < s->len && buf[i] == '[') {
      s->open = i++;
    }
    if (j > i && buf[j - 1] == ']') {
      s->close = j - 1;
    }
  }
  s->prefix = i;
  if (s->format != simdjson::stream_format::whitespace_delimited &&
      s->format != simdjson::stream_format::newline_delimited && s->batch_size < s->len) {
    // A restart in the middle of the input would miss a separator, so one
    // batch covers the whole input.
    s->batch_size = s->len;
  }
  return true;
}

// A stream whose input is still zstd (zstd_frames), before it starts:
// decompresses its input on up to `threads` threads and reads that instead.
bool stream_inflate(StreamObject *s, size_t threads) {
  PyObject *d = decompressed_input(s->source, threads);
  if (d == nullptr) {
    return false;
  }
  delete s->copy;
  s->copy = nullptr;
  Py_SETREF(s->source, d);
  s->zstd_frames = false;
  return stream_set_input(s, PyBytes_AS_STRING(d), size_t(PyBytes_GET_SIZE(d)));
}

// The stream of the documents in data. With defer_zstd, zstd data in one of
// the formats that threads cut into pieces is kept compressed (zstd_frames):
// run_stream then reads its frames in blocks, or decompresses it all.
// in_place (_inplace=True, from _many_source): a mutable memoryview parsed
// where it is, without a copy; the caller does not change it meanwhile, and
// the SIMDJSON_PADDING bytes after it are readable.
PyObject *make_stream(PyObject *args, PyObject *kwargs, bool lazy, size_t threads = 1,
                      bool defer_zstd = false, bool in_place = false) {
  static const char *kwlist[] = {"data", "format", "batch_size", nullptr};
  PyObject *data;
  OwnedRef decompressed; // the decompressed input, if it was compressed
  const char *format = "whitespace";
  Py_ssize_t batch_size = Py_ssize_t(simdjson::dom::DEFAULT_BATCH_SIZE);
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|$sn",
                                   const_cast<char **>(kwlist), &data, &format,
                                   &batch_size)) {
    return nullptr;
  }
  simdjson::stream_format fmt;
  if (strcmp(format, "whitespace") == 0) {
    fmt = simdjson::stream_format::whitespace_delimited;
  } else if (strcmp(format, "lines") == 0) {
    fmt = simdjson::stream_format::newline_delimited;
  } else if (strcmp(format, "json_seq") == 0) {
    fmt = simdjson::stream_format::json_sequence;
  } else if (strcmp(format, "comma") == 0) {
    fmt = simdjson::stream_format::comma_delimited;
  } else if (strcmp(format, "array") == 0) {
    fmt = simdjson::stream_format::comma_delimited_array;
  } else {
    PyErr_Format(PyExc_ValueError,
                 "format must be 'whitespace', 'lines', 'json_seq', 'comma' or "
                 "'array', not '%s'", format);
    return nullptr;
  }
  if (batch_size < 64) {
    PyErr_SetString(PyExc_ValueError, "batch_size must be at least 64");
    return nullptr;
  }
  bool zstd_frames = false;
  if (compressed::codec c = input_codec(data); c != compressed::codec::none) {
    zstd_frames = defer_zstd && c == compressed::codec::zstd &&
                  (fmt == simdjson::stream_format::whitespace_delimited ||
                   fmt == simdjson::stream_format::newline_delimited);
    // Kept compressed: a bytes object (a copy of anything else, which is
    // small), read in place by the threads without the GIL.
    decompressed.p = !zstd_frames         ? decompressed_input(data, threads)
                     : PyBytes_Check(data) ? Py_NewRef(data)
                                           : PyBytes_FromObject(data);
    if (decompressed.p == nullptr) {
      return nullptr;
    }
    data = decompressed.p; // a new bytes object, held by the stream as its source
  }
  const char *buf = nullptr;
  Py_ssize_t len = 0;
  bool must_copy = false;
  PyObject *view = nullptr; // our view of a read-only memoryview
  if (PyBytes_Check(data)) {
    buf = PyBytes_AS_STRING(data);
    len = PyBytes_GET_SIZE(data);
  } else if (PyUnicode_Check(data)) {
    buf = PyUnicode_AsUTF8AndSize(data, &len);
    if (buf == nullptr) {
      return nullptr;
    }
  } else if (PyMemoryView_Check(data) && (in_place || immutable_exporter(data))) {
    // A view of bytes, or of an mmap opened with ACCESS_READ: parsed in place.
    // We parse through a view of our own, so the buffer stays exported (an
    // mmap cannot be closed) even if the caller releases its memoryview.
    view = PyMemoryView_FromObject(data);
    if (view == nullptr) {
      return nullptr;
    }
    buf = static_cast<const char *>(PyMemoryView_GET_BUFFER(view)->buf);
    len = PyMemoryView_GET_BUFFER(view)->len;
  } else if (PyByteArray_Check(data) || PyMemoryView_Check(data)) {
    must_copy = true; // mutable: parse a copy
  } else {
    PyErr_Format(PyExc_TypeError,
                 "Input must be bytes, bytearray, memoryview, or str, not %.200s",
                 Py_TYPE(data)->tp_name);
    return nullptr;
  }
  StreamObject *s = PyObject_New(StreamObject, StreamType);
  if (s == nullptr) {
    Py_XDECREF(view);
    return nullptr;
  }
  s->source = nullptr;
  s->copy = nullptr;
  s->text = nullptr;
  s->stream = nullptr;
  s->p = nullptr;
  new (&s->it) document_stream::iterator();
  s->format = fmt;
  s->batch_size = size_t(batch_size);
  s->lazy = lazy;
  s->done = false;
  s->active = false;
  s->base = 0;
  s->last_end = 0;
  s->no_fallback = s->need_fallback = s->borrowed_parser = s->running = false;
  s->fields = nullptr;
  s->owns_fields = false;
  s->on_demand = s->chunk = false;
  s->od = nullptr;
  s->plan = nullptr;
  s->zstd_frames = zstd_frames;
  s->count_only = false;
  s->where = nullptr;
  s->partial = s->stopped = false;
  PyObject *self = reinterpret_cast<PyObject *>(s);
  if (must_copy) {
    PyObject *b = PyBytes_FromObject(data);
    if (b == nullptr) {
      Py_DECREF(self);
      return nullptr;
    }
    s->source = b;
    buf = PyBytes_AS_STRING(b);
    len = PyBytes_GET_SIZE(b);
  } else if (view != nullptr) {
    s->source = view;
  } else {
    s->source = Py_NewRef(data);
  }
  if (!stream_set_input(s, buf, size_t(len))) {
    Py_DECREF(self);
    return nullptr;
  }
  s->p = new (std::nothrow) parser();
  if (s->p == nullptr) {
    Py_DECREF(self);
    return PyErr_NoMemory();
  }
  s->p->number_as_string(true);
  return self;
}

// ---------------------------------------------------------------------------
// Streams over several threads (threads=N). The input is cut into slices of
// kSlice bytes, whose ends snap forward to a delimiter that cannot occur
// inside a document: just after a line feed, or just before a record
// separator (json_seq). The slices are adjacent and do not overlap, so
// concatenating them in index order is the input order. A slice that falls
// inside a document longer than the slice snaps to an empty range; that
// document belongs to the preceding slice and is parsed once. Each worker has
// its own parser (threaded off: the parallelism is across slices) and its own
// list.
//
// The slices are split into one contiguous block per worker. A worker claims
// the slices of its own block in order (fetch_add on the block's counter),
// then those left in the other blocks. Each worker thus reads one region of
// the input, as it would with one chunk per worker, and the small slices
// still balance the load at the end (a long record, a slow fn). Reading one
// region also keeps the pages of the input near the core that reads them:
// on two sockets, the kernel's NUMA balancing moves them there when the same
// input is read again, which slices taken in turn by all the workers would
// defeat.
//
// Without the GIL (free-threaded Python), the workers run at the same time.
// With it, the calling thread does all the work.
//
// The result is that of one thread: at the first slice where anything other
// than plain documents shows up (an error, a document that only json
// accepts), the documents before it are kept and the calling thread goes on
// from there as a stream without threads would. (fn may then have been
// called on documents after that point, in other threads.) A raw line feed
// inside a whitespace-delimited document is such a case: the slice stops and
// the calling thread finishes the document.
// ---------------------------------------------------------------------------

// A stream over [from, to) of the input of `whole`, sharing its buffer; or,
// with block, over [from, to) of block (a padded buffer, which must outlive
// the stream: a block of zstd frames, skipping `prefix` bytes at its start).
// A chunk of a parallel run uses this thread's chunk parser when it is free.
StreamObject *stream_over(StreamObject *whole, size_t from, size_t to, bool chunk = false,
                          const char *block = nullptr, size_t prefix = 0) {
  StreamObject *s = PyObject_New(StreamObject, StreamType);
  if (s == nullptr) {
    return nullptr;
  }
  s->source = Py_NewRef(whole->source);
  s->copy = nullptr;
  s->text = nullptr;
  s->stream = nullptr;
  s->p = nullptr;
  new (&s->it) document_stream::iterator();
  s->buf = block != nullptr ? block : whole->buf;
  s->len = to;
  s->text_len = block != nullptr ? to : whole->len;
  s->batch_size = whole->batch_size;
  s->format = whole->format;
  s->lazy = whole->lazy;
  s->done = false;
  s->active = false;
  s->base = 0;
  s->last_end = from;
  s->prefix = block != nullptr ? prefix : whole->prefix;
  s->open = whole->open;
  s->close = whole->close;
  s->no_fallback = s->need_fallback = s->borrowed_parser = s->running = false;
  s->fields = whole->fields; // whole outlives its chunks
  s->owns_fields = false;
  s->on_demand = whole->on_demand;
  s->chunk = chunk;
  s->zstd_frames = false;
  s->od = nullptr;
  s->plan = whole->plan;
  s->count_only = whole->count_only;
  s->where = whole->where;
  s->partial = !chunk && whole->partial; // a chunk fails instead, for the one-thread run
  s->stopped = false;
  if (chunk && !g_thread_parser.chunk_parser_busy) {
    if (g_thread_parser.chunk_parser == nullptr) {
      register_thread_cleanup();
      g_thread_parser.chunk_parser = new (std::nothrow) parser();
    }
    if (g_thread_parser.chunk_parser != nullptr) {
      s->p = g_thread_parser.chunk_parser;
      s->borrowed_parser = g_thread_parser.chunk_parser_busy = true;
    }
  }
  if (s->p == nullptr) {
    s->p = new (std::nothrow) parser();
  }
  if (s->p == nullptr) {
    Py_DECREF(reinterpret_cast<PyObject *>(s));
    PyErr_NoMemory();
    return nullptr;
  }
  s->p->number_as_string(true);
  // simdjson's streams run stage 1 of the next batch in a thread of their
  // own; the threads of a parallel run already use all the cores.
  s->p->threaded = !chunk;
  return s;
}

// Work that pool workers can help with: work() takes pieces of it until
// none is left. active counts the workers inside work(), guarded by the
// pool's mutex.
struct PoolTask {
  size_t active = 0;
  virtual void work() = 0;
  virtual ~PoolTask() = default;
};

struct ParallelRun : PoolTask {
  // 256 KiB. Past this, slices run out and a long record keeps one worker
  // busy while the others have nothing left to claim.
  static constexpr size_t kSlice = 256 << 10;

  StreamObject *whole;
  PyObject *fn; // borrowed, or nullptr
  bool drop_none = false; // map_many(drop_none=True): fn's None results are not kept
  bool counting = false;  // count_many: the documents are counted, not kept
  char delimiter = '\n';
  bool snap_after = true; // false: the next slice starts on the delimiter
  // zstd input (whole->zstd_frames): chunk i is block i of these frames,
  // which the worker decompresses into a buffer of its own.
  const compressed::Blocks *frames = nullptr;
  struct Chunk {
    // The chunk's results (owned references). A plain vector, not a list:
    // the caller moves them into its list without touching their reference
    // counts, which other threads own (each change would be atomic).
    std::vector<PyObject *> items;
    bool failed = false;       // stopped before the end of the chunk
    PyObject *exc = nullptr;   // the exception fn raised, if it did
    size_t resume_at = 0;      // where the one-thread run goes on
    size_t size = 0;           // frames: the bytes of the decompressed block
    size_t count = 0;          // counting: the documents read
  };
  std::vector<Chunk> chunks;
  // Block b holds the slices [next, end) not yet claimed. Padded to 64 bytes
  // so that the counters of two workers rarely share a cache line (alignas
  // would need aligned new, missing before macOS 10.13).
  struct Block {
    std::atomic<size_t> next{0};
    size_t end = 0;
    char pad[64 - sizeof(std::atomic<size_t>) - sizeof(size_t)];
  };
  std::unique_ptr<Block[]> blocks;
  size_t nblocks = 0;
  static inline std::atomic<size_t> g_next_worker{0}; // numbers the threads that ever worked
  alignas(64) std::atomic<size_t> first_failure{SIZE_MAX};

  // One block of adjacent slices per worker.
  void split(size_t workers) {
    nblocks = std::max<size_t>(1, std::min(workers, chunks.size()));
    blocks.reset(new Block[nblocks]);
    for (size_t b = 0; b < nblocks; b++) {
      blocks[b].next.store(chunks.size() * b / nblocks, std::memory_order_relaxed);
      blocks[b].end = chunks.size() * (b + 1) / nblocks;
    }
  }

  struct Range {
    size_t begin;
    size_t end;
  };

  // Slice i is [snap(i * kSlice), snap((i + 1) * kSlice)), and [0, snap(kSlice))
  // for the first. snap moves forward to the delimiter: just past it, or onto
  // it when the next slice must start there.
  Range slice_bounds(size_t index) const {
    const char *data = whole->buf;
    const size_t size = whole->len;
    const size_t raw = index * kSlice;
    // Just past (or onto) the first delimiter in [want, limit), or SIZE_MAX.
    auto snap = [&](size_t want, size_t limit) -> size_t {
      if (want >= limit) {
        return SIZE_MAX;
      }
      const void *hit = memchr(data + want, delimiter, limit - want);
      if (hit == nullptr) {
        return SIZE_MAX;
      }
      size_t at = size_t(static_cast<const char *>(hit) - data);
      return snap_after ? at + 1 : at;
    };
    const size_t want_end = std::min(size, raw > SIZE_MAX - kSlice ? size : raw + kSlice);
    size_t begin = 0;
    if (raw != 0) {
      // A slice with no delimiter in its own bytes is inside a document that
      // started before it: begin and end would snap to the same place. Only
      // the slice's bytes are searched, so the work stays linear (each slice
      // within a long document would otherwise scan to its end).
      begin = snap(raw, want_end);
      if (begin == SIZE_MAX) {
        return {raw, raw};
      }
    }
    size_t end = snap(want_end, size);
    return {begin, end == SIZE_MAX ? size : end};
  }

  void note_failure(size_t i) {
    size_t f = first_failure.load();
    while (i < f && !first_failure.compare_exchange_weak(f, i)) {
    }
  }

  // Block i of the frames, decompressed into zw.buf (padded): false if the
  // block is not valid zstd, or does not end with a line feed (but for the
  // last one), so that a document could span two blocks.
  bool inflate_block(size_t i, compressed::Worker &zw) {
    if (zw.ctx == nullptr && (zw.ctx = ZSTD_createDCtx()) == nullptr) {
      return false;
    }
    bool ok;
    size_t size = 0;
    Py_BEGIN_ALLOW_THREADS
    ok = compressed::decompress_block(zw, whole->buf, *frames, i, simdjson::SIMDJSON_PADDING,
                                      &size);
    Py_END_ALLOW_THREADS
    chunks[i].size = size;
    return ok && (i + 1 == frames->count() || size == 0 || zw.buf[size - 1] == '\n');
  }

  // On an attached thread. zw: the worker's zstd context and buffer.
  void run_chunk(size_t i, compressed::Worker &zw) {
    Chunk &c = chunks[i];
    StreamObject *st;
    if (frames != nullptr) {
      c.resume_at = 0; // in the block
      if (!inflate_block(i, zw)) {
        c.failed = true;
        note_failure(i);
        return;
      }
      if (c.size == 0) {
        return;
      }
      // As parse_many, the first block skips a byte order mark.
      size_t prefix = i == 0 && c.size >= 3 && memcmp(zw.buf, "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;
      st = stream_over(whole, 0, c.size, true, zw.buf, prefix);
    } else {
      Range range = slice_bounds(i);
      c.resume_at = range.begin;
      if (range.begin >= range.end) {
        return; // inside a document longer than the slice: parsed with the previous one
      }
      st = stream_over(whole, range.begin, range.end, true);
    }
    if (st == nullptr) {
      PyErr_Clear(); // the one-thread run will report it
      c.failed = true;
    } else {
      st->no_fallback = true;
      while (first_failure.load(std::memory_order_relaxed) > i) {
        size_t before = st->last_end;
        PyObject *v = stream_next_locked(st);
        if (v == nullptr) {
          if (PyErr_Occurred() || st->need_fallback) {
            PyErr_Clear(); // reported again by the one-thread run
            c.failed = true;
            c.resume_at = before;
          }
          break;
        }
        c.resume_at = st->last_end;
        if (counting) {
          Py_DECREF(v);
          c.count++;
          continue;
        }
        if (fn != nullptr) {
          PyObject *r = PyObject_CallOneArg(fn, v);
          Py_DECREF(v);
          if (r == nullptr) {
            PyObject *t, *val, *tb;
            PyErr_Fetch(&t, &val, &tb);
            PyErr_NormalizeException(&t, &val, &tb);
            if (tb != nullptr && val != nullptr) {
              PyException_SetTraceback(val, tb);
            }
            Py_XDECREF(t);
            Py_XDECREF(tb);
            c.exc = val;
            c.failed = true;
            break;
          }
          v = r;
          if (drop_none && v == Py_None) {
            Py_DECREF(v);
            continue;
          }
        }
        try {
          c.items.push_back(v);
        } catch (...) {
          Py_DECREF(v);
          c.failed = true;
          break;
        }
      }
    }
    Py_XDECREF(reinterpret_cast<PyObject *>(st));
    if (c.failed) {
      note_failure(i);
    }
  }

  // Takes the slices of its own block, then those left in the others, until
  // none is left, letting the garbage collector of other threads run between
  // slices. A block is left at its first slice past a failure: the failure
  // only moves down, so the slices after it are not needed.
  void work() override {
    // The same thread starts on the same block at every call: the pool keeps
    // its threads, so each one keeps reading the same region of the input.
    thread_local size_t worker = g_next_worker.fetch_add(1);
    size_t me = worker % nblocks;
    compressed::Worker zw; // frames: this call's zstd context and buffer
    for (size_t k = 0; k < nblocks; k++) {
      Block &b = blocks[(me + k) % nblocks];
      for (;;) {
        size_t i = b.next.fetch_add(1);
        if (i >= b.end || i > first_failure.load()) {
          break;
        }
        run_chunk(i, zw);
        Py_BEGIN_ALLOW_THREADS
        Py_END_ALLOW_THREADS
      }
    }
  }
};

#ifdef Py_GIL_DISABLED
// Worker threads for the parallel streams, started once and kept: starting
// and ending threads (with their Python thread states) cost about as much
// as the parsing on many cores. Idle workers are detached from Python and
// wait for tasks: a task is a run to help with. A caller does the work of
// its run too; at the end, it takes back the tasks that no worker started
// and waits only for the workers that did start, so concurrent and nested
// runs cannot deadlock.
struct WorkerPool {
  std::mutex mu;
  std::condition_variable wake; // tasks, or stopping
  std::condition_variable done; // a worker finished a task, or exited
  std::deque<PoolTask *> tasks;
  PyInterpreterState *interp = nullptr;
  size_t workers = 0;
  size_t ready = 0; // workers with a thread state, waiting for tasks
  size_t exited = 0;
  bool stopping = false;
  // release(): each worker frees its parsers and caches (they are
  // thread-local) when it sees a new generation, and counts itself in
  // `released`.
  size_t release_gen = 0;
  size_t released = 0;
};
WorkerPool *g_pool = nullptr; // never freed: its threads may outlive anything
std::mutex g_pool_mu;
// Inside a run of the pool (a worker, or a caller doing its share): release()
// must not wait for the workers there, since it may be one of them.
thread_local int t_in_run = 0;

void pool_worker(WorkerPool *pool) {
  PyThreadState *ts = PyThreadState_New(pool->interp);
  size_t seen; // the release generation this worker has handled
  {
    std::lock_guard<std::mutex> lk(pool->mu);
    pool->ready++;
    seen = pool->release_gen;
  }
  pool->done.notify_all();
  for (;;) {
    PoolTask *run = nullptr;
    {
      std::unique_lock<std::mutex> lk(pool->mu);
      pool->wake.wait(lk, [pool, &seen] {
        return pool->stopping || !pool->tasks.empty() || seen != pool->release_gen;
      });
      if (seen != pool->release_gen) {
        seen = pool->release_gen;
      } else if (pool->tasks.empty()) {
        break; // stopping
      } else {
        run = pool->tasks.front();
        pool->tasks.pop_front();
        run->active++;
      }
    }
    if (run == nullptr) { // release()
      if (ts != nullptr) {
        PyEval_RestoreThread(ts);
        release_thread_state();
        PyEval_SaveThread();
      }
      {
        std::lock_guard<std::mutex> lk(pool->mu);
        pool->released++;
      }
      pool->done.notify_all();
      continue;
    }
    if (ts != nullptr) {
      PyEval_RestoreThread(ts);
      t_in_run++;
      run->work();
      t_in_run--;
      release_large_chunk_parser();
      PyEval_SaveThread();
    }
    {
      std::lock_guard<std::mutex> lk(pool->mu);
      run->active--;
    }
    pool->done.notify_all();
  }
  if (ts != nullptr) {
    PyEval_RestoreThread(ts);
    PyThreadState_Clear(ts);
    PyThreadState_DeleteCurrent();
  }
  {
    std::lock_guard<std::mutex> lk(pool->mu);
    pool->exited++;
  }
  pool->done.notify_all();
}

// The pool, with at least n workers (fewer if threads cannot be started).
// New workers create their thread states before any work is handed out:
// CPython may stop the world to make room for a thread state, which must
// then wait for every attached thread, including busy workers. So the
// caller waits, detached, for the new workers to be ready. (No lock is held
// while a thread waits for others.)
WorkerPool *get_pool(size_t n) {
  WorkerPool *pool;
  size_t target;
  {
    std::lock_guard<std::mutex> g(g_pool_mu);
    PyInterpreterState *interp = PyInterpreterState_Get();
    if (g_pool == nullptr) {
      g_pool = new (std::nothrow) WorkerPool();
      if (g_pool == nullptr) {
        return nullptr;
      }
      g_pool->interp = interp;
    }
    pool = g_pool;
    if (pool->interp != interp || pool->stopping) {
      return nullptr; // another interpreter, or exiting: no helpers
    }
    while (pool->workers < std::min<size_t>(n, 1024)) {
      try {
        std::thread(pool_worker, pool).detach();
      } catch (...) {
        break;
      }
      std::lock_guard<std::mutex> lk(pool->mu);
      pool->workers++;
    }
    target = pool->workers;
  }
  bool waiting;
  {
    std::lock_guard<std::mutex> lk(pool->mu);
    waiting = pool->ready < target;
  }
  if (waiting) {
    Py_BEGIN_ALLOW_THREADS
    std::unique_lock<std::mutex> lk(pool->mu);
    pool->done.wait(lk, [pool, target] { return pool->ready >= target; });
    Py_END_ALLOW_THREADS
  }
  return pool;
}

// atexit: the workers delete their thread states while the interpreter is
// still alive, then exit.
PyObject *stop_pool(PyObject *, PyObject *) {
  WorkerPool *pool;
  {
    std::lock_guard<std::mutex> g(g_pool_mu);
    pool = g_pool;
  }
  if (pool != nullptr) {
    Py_BEGIN_ALLOW_THREADS
    std::unique_lock<std::mutex> lk(pool->mu);
    pool->stopping = true;
    pool->wake.notify_all();
    pool->done.wait(lk, [pool] { return pool->exited == pool->workers; });
    Py_END_ALLOW_THREADS
  }
  Py_RETURN_NONE;
}

// Runs task->work() in the calling thread, helped by up to nthreads - 1
// pool workers; returns when the task is done.
void run_on_pool(PoolTask *task, size_t nthreads) {
  WorkerPool *pool = nthreads > 1 ? get_pool(nthreads - 1) : nullptr;
  if (pool != nullptr) {
    {
      std::lock_guard<std::mutex> lk(pool->mu);
      for (size_t t = 1; t < nthreads; t++) {
        pool->tasks.push_back(task);
      }
    }
    pool->wake.notify_all();
  }
  t_in_run++;
  task->work(); // the calling thread too
  t_in_run--;
  release_large_chunk_parser();
  if (pool != nullptr) {
    Py_BEGIN_ALLOW_THREADS
    std::unique_lock<std::mutex> lk(pool->mu);
    for (auto it = pool->tasks.begin(); it != pool->tasks.end();) {
      it = *it == task ? pool->tasks.erase(it) : it + 1;
    }
    pool->done.wait(lk, [task] { return task->active == 0; });
    Py_END_ALLOW_THREADS
  }
}

// release(): the idle workers free their parsers and caches; the calling
// thread waits for them (detached), unless it is inside a run, where it may
// be a worker itself, or the workers may be waiting for its run. A worker
// busy with another thread's run does its part when that run is done.
void release_pool() {
  WorkerPool *pool;
  {
    std::lock_guard<std::mutex> g(g_pool_mu);
    pool = g_pool;
  }
  if (pool == nullptr) {
    return;
  }
  size_t gen, target;
  {
    std::lock_guard<std::mutex> lk(pool->mu);
    if (pool->stopping || pool->interp != PyInterpreterState_Get()) {
      return;
    }
    gen = ++pool->release_gen;
    pool->released = 0;
    target = pool->ready;
  }
  pool->wake.notify_all();
  if (t_in_run > 0) {
    return;
  }
  Py_BEGIN_ALLOW_THREADS
  std::unique_lock<std::mutex> lk(pool->mu);
  pool->done.wait(lk, [pool, gen, target] {
    return pool->released >= target || pool->release_gen != gen || pool->stopping;
  });
  Py_END_ALLOW_THREADS
}

#ifndef _WIN32
// A forked child has none of the workers: forget the pool (and its mutexes,
// which another thread may have held during the fork).
void pool_after_fork() {
  g_pool = nullptr;
  new (&g_pool_mu) std::mutex();
}
#endif
#endif

// All the results (documents, or fn of each) of the stream `whole`, as a
// list, using up to `threads` threads.
//
// zstd input (whole->zstd_frames) is read in a single pass when it has
// several frames: each chunk of the run is a block of whole frames (about
// kSlice bytes once decompressed), which a worker decompresses into a buffer
// of its own and parses at once. The decompressed input never exists in full.
// At the first failure (as for slices, or a block that is not valid zstd or
// does not end with a line feed), the input is decompressed in full and the
// calling thread goes on from the same place: the results and errors are
// those of the uncompressed input.
// The list of the documents of whole (or of fn's results), or with
// whole->count_only, their number (an int).
PyObject *run_stream(StreamObject *whole, PyObject *fn, size_t threads, bool drop_none,
                     size_t *consumed = nullptr) {
  if (consumed != nullptr) {
    *consumed = whole->len; // all of it, unless a partial stream stops before
  }
  PyObject *result = PyList_New(0);
  if (result == nullptr) {
    return nullptr;
  }
  size_t resume_at = 0;
  size_t counted = 0;
#ifdef Py_GIL_DISABLED
  compressed::Blocks frames;
  bool use_frames = false;
  size_t frames_size = 0; // the decompressed size, as plan_blocks estimates it
  if (whole->zstd_frames && threads > 1) {
    use_frames = compressed::plan_blocks(whole->buf, whole->len, ParallelRun::kSlice, frames) &&
                 frames.count() >= 2;
    for (const compressed::Frame &fr : frames.frames) {
      size_t add = fr.known ? fr.dsize : (fr.csize > SIZE_MAX / 4 ? SIZE_MAX / 4 : fr.csize * 4);
      frames_size = add > SIZE_MAX - frames_size ? SIZE_MAX : frames_size + add;
    }
  }
  if (whole->zstd_frames && !use_frames && !stream_inflate(whole, threads)) {
    Py_DECREF(result);
    return nullptr;
  }
  if (use_frames || (threads > 1 && whole->len >= (size_t(1) << 17))) {
    ParallelRun run;
    run.frames = use_frames ? &frames : nullptr;
    run.whole = whole;
    run.fn = fn;
    run.drop_none = drop_none;
    run.counting = whole->count_only;
    // json_seq snaps onto the record separator so the next slice starts with
    // it. Stage 1 finds a scalar value from that separator; a slice that
    // started after it would drop the separator and mis-parse the scalar.
    bool seq = whole->format == simdjson::stream_format::json_sequence;
    run.delimiter = seq ? '\x1e' : '\n';
    run.snap_after = !seq;
    run.chunks.resize(use_frames ? frames.count() : (whole->len - 1) / ParallelRun::kSlice + 1);
    // Starting a thread costs about as much as building 512 KB of documents.
    size_t bytes = use_frames ? frames_size : whole->len;
    size_t nthreads = std::min({threads, run.chunks.size(), std::max<size_t>(bytes >> 19, 1)});
    run.split(nthreads);
    run_on_pool(&run, nthreads);
    size_t f = run.first_failure.load();
    size_t total = 0;
    for (size_t i = 0; i < run.chunks.size() && i <= f; i++) {
      total += run.chunks[i].items.size();
      counted += run.chunks[i].count;
    }
    PyObject *exc = nullptr;
    int rc = 0;
    if (total > 0) {
      Py_DECREF(result);
      result = PyList_New(Py_ssize_t(total));
      rc = result == nullptr ? -1 : 0;
    }
    size_t k = 0;
    for (size_t i = 0; i < run.chunks.size(); i++) {
      ParallelRun::Chunk &c = run.chunks[i];
      if (i <= f && rc == 0) {
        for (PyObject *v : c.items) { // the list takes the references
          PyList_SET_ITEM(result, Py_ssize_t(k++), v);
        }
      } else {
        for (PyObject *v : c.items) {
          Py_DECREF(v);
        }
      }
      c.items.clear();
      if (i == f) {
        exc = c.exc;
        resume_at = c.resume_at;
      } else {
        Py_XDECREF(c.exc);
      }
    }
    if (rc < 0) {
      Py_XDECREF(exc);
      return nullptr;
    }
    if (exc != nullptr) { // fn raised: as it would have without threads
      Py_DECREF(result);
      PyErr_SetObject(reinterpret_cast<PyObject *>(Py_TYPE(exc)), exc);
      Py_DECREF(exc);
      return nullptr;
    }
    if (f == SIZE_MAX) {
      if (whole->count_only) {
        Py_DECREF(result);
        return PyLong_FromSize_t(counted);
      }
      return result;
    }
    if (use_frames) {
      // The blocks before f were all read: their sizes give the offset of
      // block f in the decompressed input.
      for (size_t i = 0; i < f; i++) {
        resume_at += run.chunks[i].size;
      }
      if (!stream_inflate(whole, threads)) {
        Py_DECREF(result);
        return nullptr;
      }
    }
  }
#endif
  if (whole->zstd_frames && !stream_inflate(whole, threads)) {
    Py_DECREF(result);
    return nullptr;
  }
  // One thread, from resume_at to the end.
  StreamObject *st = resume_at == 0 ? reinterpret_cast<StreamObject *>(
                                          Py_NewRef(reinterpret_cast<PyObject *>(whole)))
                                    : stream_over(whole, resume_at, whole->len);
  if (st == nullptr) {
    Py_DECREF(result);
    return nullptr;
  }
  for (;;) {
    PyObject *v = stream_next_locked(st);
    if (v == nullptr) {
      break;
    }
    if (whole->count_only) {
      Py_DECREF(v);
      counted++;
      continue;
    }
    if (fn != nullptr) {
      PyObject *r = PyObject_CallOneArg(fn, v);
      Py_DECREF(v);
      if (r == nullptr) {
        break;
      }
      v = r;
      if (drop_none && v == Py_None) {
        Py_DECREF(v);
        continue;
      }
    }
    int rc = PyList_Append(result, v);
    Py_DECREF(v);
    if (rc < 0) {
      break;
    }
  }
  if (consumed != nullptr && st->stopped) {
    *consumed = st->last_end;
  }
  Py_DECREF(reinterpret_cast<PyObject *>(st));
  if (PyErr_Occurred()) {
    Py_DECREF(result);
    return nullptr;
  }
  if (whole->count_only) {
    Py_DECREF(result);
    return PyLong_FromSize_t(counted);
  }
  return result;
}

// Removes the keyword `threads` from kwargs (into *threads: 0 when absent or
// None, else at least 1); returns the remaining keywords (new reference).
PyObject *take_threads(PyObject *kwargs, Py_ssize_t *threads, bool *given) {
  *threads = 0;
  *given = false;
  if (kwargs == nullptr) {
    return nullptr;
  }
  PyObject *rest = PyDict_Copy(kwargs);
  if (rest == nullptr) {
    return nullptr;
  }
  PyObject *t = PyDict_GetItemString(rest, "threads"); // borrowed
  if (t == nullptr) {
    return rest;
  }
  Py_INCREF(t);
  PyDict_DelItemString(rest, "threads");
  *given = true;
  if (t != Py_None) {
    Py_ssize_t n = PyNumber_AsSsize_t(t, PyExc_OverflowError);
    if (n == -1 && PyErr_Occurred()) {
      Py_DECREF(t);
      Py_DECREF(rest);
      return nullptr;
    }
    if (n < 0) {
      PyErr_SetString(PyExc_ValueError, "threads must be at least 0 (0: one per processor)");
      Py_DECREF(t);
      Py_DECREF(rest);
      return nullptr;
    }
    *threads = n == 0 ? Py_ssize_t(std::max(1u, std::thread::hardware_concurrency())) : n;
  } else {
    *threads = Py_ssize_t(std::max(1u, std::thread::hardware_concurrency()));
  }
  Py_DECREF(t);
  return rest;
}

// Removes the keyword `name` from the dict kwargs (may be nullptr); returns
// its value (new reference), or nullptr when absent or on error.
PyObject *pop_keyword(PyObject *kwargs, const char *name) {
  if (kwargs == nullptr) {
    return nullptr;
  }
  PyObject *v = PyDict_GetItemString(kwargs, name); // borrowed
  if (v == nullptr) {
    return nullptr;
  }
  Py_INCREF(v);
  if (PyDict_DelItemString(kwargs, name) < 0) {
    Py_DECREF(v);
    return nullptr;
  }
  return v;
}

// The stream for loads_many/parse_many/map_many; with threads, the list of
// all results instead. With fields (not for parse_many), the values at the
// fields' pointers come instead of the documents.
PyObject *stream_or_list(PyObject *args, PyObject *kwargs, bool lazy, PyObject *fn,
                         bool force_list, bool allow_fields, bool drop_none = false,
                         bool count_only = false) {
  Py_ssize_t threads;
  bool given;
  PyObject *rest = take_threads(kwargs, &threads, &given);
  if (rest == nullptr && PyErr_Occurred()) {
    return nullptr;
  }
  // _partial (from _many_source): a window of a larger input; the result is
  // (result, bytes consumed), and with _partial=True a last document cut
  // short is left for the next window.
  int partial = -1;
  {
    PyObject *flag = pop_keyword(rest, "_partial");
    if (flag != nullptr) {
      partial = PyObject_IsTrue(flag);
      Py_DECREF(flag);
      if (partial < 0) {
        Py_XDECREF(rest);
        return nullptr;
      }
      force_list = true;
    } else if (PyErr_Occurred()) {
      Py_XDECREF(rest);
      return nullptr;
    }
  }
  Filter *where = nullptr;
  {
    PyObject *spec = pop_keyword(rest, "where");
    if (!PyErr_Occurred() && spec != nullptr && spec != Py_None) {
      where = compile_where(spec);
    }
    Py_XDECREF(spec);
    if (PyErr_Occurred()) {
      Py_XDECREF(rest);
      return nullptr;
    }
  }
  Fields *fields = nullptr;
  PyObject *plan = nullptr;
  if (allow_fields) {
    PyObject *spec = pop_keyword(rest, "fields");
    PyObject *dflt = PyErr_Occurred() ? nullptr : pop_keyword(rest, "default");
    PyObject *type = PyErr_Occurred() ? nullptr : pop_keyword(rest, "type");
    if (!PyErr_Occurred() && type != nullptr && type != Py_None) {
      if (lazy) {
        PyErr_SetString(PyExc_ValueError, "type cannot be combined with lazy=True");
      } else if (spec != nullptr && spec != Py_None) {
        PyErr_SetString(PyExc_ValueError, "type cannot be combined with fields");
      } else {
        plan = get_plan(type);
      }
    }
    Py_XDECREF(type);
    if (PyErr_Occurred()) {
      // reported below
    } else if (spec != nullptr && spec != Py_None) {
      if (lazy) {
        PyErr_SetString(PyExc_ValueError, "fields cannot be combined with lazy=True");
      } else {
        fields = compile_fields(spec, dflt);
      }
    } else if (dflt != nullptr) {
      PyErr_SetString(PyExc_TypeError, "default requires fields");
    }
    Py_XDECREF(spec);
    Py_XDECREF(dflt);
    if (PyErr_Occurred()) {
      Py_XDECREF(rest);
      delete fields;
      delete where;
      Py_XDECREF(plan);
      return nullptr;
    }
  }
#ifdef Py_GIL_DISABLED
  bool defer_zstd = given && threads > 1; // read in blocks by run_stream
#else
  bool defer_zstd = false; // one thread does the work
#endif
  bool in_place = false;
  {
    PyObject *flag = pop_keyword(rest, "_inplace");
    in_place = flag != nullptr && flag == Py_True;
    Py_XDECREF(flag);
    if (PyErr_Occurred()) {
      Py_XDECREF(rest);
      delete fields;
      delete where;
      Py_XDECREF(plan);
      return nullptr;
    }
  }
  PyObject *self = make_stream(args, rest, lazy, given ? size_t(threads) : 1, defer_zstd,
                               in_place);
  Py_XDECREF(rest);
  if (self == nullptr) {
    delete fields;
    delete where;
    Py_XDECREF(plan);
    return nullptr;
  }
  StreamObject *st = reinterpret_cast<StreamObject *>(self);
  st->fields = fields;
  st->plan = plan;
  st->where = where;
  st->count_only = count_only;
  st->partial = partial > 0;
  st->owns_fields = true;
  // On-Demand splits documents on white space, like these two formats. It
  // makes the fields, or counts (count_many), and checks where= on the way;
  // documents built whole take the DOM path.
  if (where != nullptr) {
    where_on_demand(where, fields);
  }
  st->on_demand = (fields != nullptr || count_only) &&
                  (where != nullptr ? where->on_demand : fields == nullptr || fields->on_demand) &&
                  (st->format == simdjson::stream_format::whitespace_delimited ||
                   st->format == simdjson::stream_format::newline_delimited);
  if (!given && !force_list) {
    return self;
  }
  StreamObject *whole = reinterpret_cast<StreamObject *>(self);
  using simdjson::stream_format;
  if (given && whole->format != stream_format::whitespace_delimited &&
      whole->format != stream_format::newline_delimited &&
      whole->format != stream_format::json_sequence) {
    Py_DECREF(self);
    PyErr_SetString(PyExc_ValueError,
                    "threads requires the format 'whitespace', 'lines' or 'json_seq'");
    return nullptr;
  }
  size_t consumed;
  PyObject *r = run_stream(whole, fn, given ? size_t(threads) : 1, drop_none, &consumed);
  Py_DECREF(self);
  if (r == nullptr || partial < 0) {
    return r;
  }
  return Py_BuildValue("(Nn)", r, Py_ssize_t(consumed));
}

// --- Sources: files, paths and responses -----------------------------------
// loads_many, map_many and count_many read a str or a bytes-like object
// themselves. Anything else (a binary file, an HTTP response, a path) goes
// to _many_source, defined in Python at the end of this file, which maps
// files into memory or reads them in windows (calling back with _partial).

PyObject *g_many_source = nullptr; // the module's _many_source (set by exec)

inline bool is_source(PyObject *x) {
  return !PyUnicode_Check(x) && !PyObject_CheckBuffer(x);
}

// The source passed as data= (borrowed), or nullptr: a file, a response or
// a path, with no data among the positional arguments.
PyObject *source_keyword(PyObject *args, Py_ssize_t positional, PyObject *kwargs) {
  if (PyTuple_GET_SIZE(args) != positional || kwargs == nullptr) {
    return nullptr;
  }
  PyObject *data = PyDict_GetItemString(kwargs, "data"); // borrowed
  return data != nullptr && is_source(data) ? data : nullptr;
}

PyObject *from_source(const char *kind, PyObject *fn, PyObject *src, PyObject *kwargs) {
  PyObject *kw = kwargs != nullptr ? PyDict_Copy(kwargs) : PyDict_New();
  if (kw == nullptr) {
    return nullptr;
  }
  if (PyDict_GetItemString(kw, "data") == src && PyDict_DelItemString(kw, "data") < 0) {
    Py_DECREF(kw);
    return nullptr;
  }
  PyObject *r = PyObject_CallFunction(g_many_source, "sOOO", kind, fn != nullptr ? fn : Py_None,
                                      src, kw);
  Py_DECREF(kw);
  return r;
}

// _zstd_stream(): a zstd decoder for data that arrives in pieces (a capsule).
// _zstd_feed(decoder, data): (the bytes decompressed from data, whether the
// last frame is complete). ValueError on invalid data.
void zstd_stream_free(PyObject *capsule) {
  ZSTD_freeDCtx(static_cast<ZSTD_DCtx *>(PyCapsule_GetPointer(capsule, "fastsimdjson.zstd")));
}

PyObject *zstd_stream(PyObject *, PyObject *) {
  ZSTD_DCtx *ctx = ZSTD_createDCtx();
  if (ctx == nullptr) {
    return PyErr_NoMemory();
  }
  PyObject *c = PyCapsule_New(ctx, "fastsimdjson.zstd", zstd_stream_free);
  if (c == nullptr) {
    ZSTD_freeDCtx(ctx);
  }
  return c;
}

PyObject *zstd_feed(PyObject *, PyObject *args) {
  PyObject *capsule;
  Py_buffer view;
  Py_ssize_t limit;
  if (!PyArg_ParseTuple(args, "Oy*n:_zstd_feed", &capsule, &view, &limit)) {
    return nullptr;
  }
  ZSTD_DCtx *ctx = static_cast<ZSTD_DCtx *>(PyCapsule_GetPointer(capsule, "fastsimdjson.zstd"));
  if (ctx == nullptr) {
    PyBuffer_Release(&view);
    return nullptr;
  }
  std::string out;
  size_t last = 1, used = 0;
  bool memory = false;
  Py_BEGIN_ALLOW_THREADS
  try {
    ZSTD_inBuffer in{view.buf, size_t(view.len), 0};
    size_t step = ZSTD_DStreamOutSize();
    for (;;) {
      size_t at = out.size();
      out.resize(at + step);
      ZSTD_outBuffer o{&out[at], step, 0};
      last = ZSTD_decompressStream(ctx, &o, &in);
      out.resize(at + o.pos);
      if (ZSTD_isError(last)) {
        break;
      }
      // Done when the input is used and the output was not full (nothing
      // left to flush), or when the output reaches the limit: highly
      // compressed input can grow without bound.
      if ((in.pos == in.size && o.pos < step) || out.size() >= size_t(limit)) {
        break;
      }
    }
    used = in.pos;
  } catch (...) {
    memory = true;
  }
  Py_END_ALLOW_THREADS
  PyBuffer_Release(&view);
  if (memory) {
    return PyErr_NoMemory();
  }
  if (ZSTD_isError(last)) {
    PyErr_Format(PyExc_ValueError, "invalid zstd data: %s", ZSTD_getErrorName(last));
    return nullptr;
  }
  return Py_BuildValue("(y#nO)", out.data(), Py_ssize_t(out.size()), Py_ssize_t(used),
                       last == 0 ? Py_True : Py_False);
}

// _in_place(view): whether a stream parses the buffer in place, without a
// padded copy (the SIMDJSON_PADDING bytes after it stay on its last page).
PyObject *in_place_private(PyObject *, PyObject *arg) {
  Py_buffer view;
  if (PyObject_GetBuffer(arg, &view, PyBUF_SIMPLE) < 0) {
    return nullptr;
  }
  bool r = !needs_unpadded(static_cast<const char *>(view.buf), size_t(view.len));
  PyBuffer_Release(&view);
  return PyBool_FromLong(r);
}

// _zstd_complete(data, limit): (the bytes of the whole zstd frames at the
// start of data, skippable frames included, that decompress() can take at
// once: their sizes known and their total at most limit; whether the first
// frame is for the streaming decoder instead).
PyObject *zstd_complete(PyObject *, PyObject *args) {
  Py_buffer view;
  Py_ssize_t limit;
  if (!PyArg_ParseTuple(args, "y*n:_zstd_complete", &view, &limit)) {
    return nullptr;
  }
  const char *p = static_cast<const char *>(view.buf);
  size_t n = size_t(view.len), pos = 0;
  unsigned long long total = 0;
  bool stream = false;
  while (pos < n) {
    unsigned long long c = ZSTD_getFrameContentSize(p + pos, n - pos);
    if (c == ZSTD_CONTENTSIZE_ERROR) {
      break; // a header cut short (or invalid: the streaming decoder reports it)
    }
    if (c == ZSTD_CONTENTSIZE_UNKNOWN || total + c > (unsigned long long)limit) {
      stream = pos == 0; // too large, or of unknown size: for the streaming decoder
      break;
    }
    size_t f = ZSTD_findFrameCompressedSize(p + pos, n - pos);
    if (ZSTD_isError(f)) {
      break; // cut short
    }
    pos += f;
    total += c;
  }
  PyBuffer_Release(&view);
  return Py_BuildValue("(nO)", Py_ssize_t(pos), stream ? Py_True : Py_False);
}

PyObject *loads_many(PyObject *, PyObject *args, PyObject *kwargs) {
  if (PyTuple_GET_SIZE(args) == 1 && is_source(PyTuple_GET_ITEM(args, 0))) {
    return from_source("loads_many", nullptr, PyTuple_GET_ITEM(args, 0), kwargs);
  }
  if (PyObject *src = source_keyword(args, 0, kwargs)) {
    return from_source("loads_many", nullptr, src, kwargs);
  }
  return stream_or_list(args, kwargs, false, nullptr, false, true);
}

// count_many(data, *, where, format, batch_size, threads): the number of
// documents of data (that satisfy where), with no Python object made for
// them.
PyObject *count_many(PyObject *, PyObject *args, PyObject *kwargs) {
  if (kwargs != nullptr) {
    for (const char *name : {"fields", "default", "type"}) {
      if (PyDict_GetItemString(kwargs, name) != nullptr) {
        PyErr_Format(PyExc_TypeError, "count_many() got an unexpected keyword argument '%s'",
                     name);
        return nullptr;
      }
    }
  }
  if (PyTuple_GET_SIZE(args) == 1 && is_source(PyTuple_GET_ITEM(args, 0))) {
    return from_source("count_many", nullptr, PyTuple_GET_ITEM(args, 0), kwargs);
  }
  if (PyObject *src = source_keyword(args, 0, kwargs)) {
    return from_source("count_many", nullptr, src, kwargs);
  }
  return stream_or_list(args, kwargs, false, nullptr, true, false, false, true);
}

PyObject *parse_many(PyObject *, PyObject *args, PyObject *kwargs) {
  return stream_or_list(args, kwargs, true, nullptr, false, false);
}

// map_many(fn, data, *, format, batch_size, threads, lazy=False, fields,
// default, drop_none=False): [fn(doc) for doc in loads_many(data)]
// (parse_many with lazy=True), with fn called in the threads; with
// drop_none, the results that are None are left out.
PyObject *map_many(PyObject *, PyObject *args, PyObject *kwargs) {
  if (PyTuple_GET_SIZE(args) < 1) {
    PyErr_SetString(PyExc_TypeError, "map_many() missing required argument 'fn'");
    return nullptr;
  }
  PyObject *fn = PyTuple_GET_ITEM(args, 0);
  if (!PyCallable_Check(fn)) {
    PyErr_SetString(PyExc_TypeError, "map_many() fn must be callable");
    return nullptr;
  }
  if (PyTuple_GET_SIZE(args) == 2 && is_source(PyTuple_GET_ITEM(args, 1))) {
    return from_source("map_many", fn, PyTuple_GET_ITEM(args, 1), kwargs);
  }
  if (PyObject *src = source_keyword(args, 1, kwargs)) {
    return from_source("map_many", fn, src, kwargs);
  }
#if defined(Py_GIL_DISABLED) && PY_VERSION_HEX >= 0x030E0000
  // Each call of a Python function takes a reference to it. Without the
  // GIL, a function made by this thread (a lambda or a function defined in
  // another function, a bound method) has a reference count that the other
  // threads change atomically, on one cache line: on 32 threads, a query
  // ran at 1 GB/s instead of 24. Functions defined at the top of a module
  // already use deferred reference counting, which does not count these
  // references; we ask for it for fn too. It is then freed by the garbage
  // collector, not as soon as its last reference goes. (No effect on an
  // object of another thread, or one the collector does not track.)
  if (kwargs != nullptr && PyDict_GetItemString(kwargs, "threads") != nullptr) {
    PyUnstable_Object_EnableDeferredRefcount(fn);
  }
#endif
  bool lazy = false, drop_none = false;
  PyObject *rest = kwargs ? PyDict_Copy(kwargs) : nullptr;
  if (kwargs != nullptr && rest == nullptr) {
    return nullptr;
  }
  if (rest != nullptr) {
    for (auto [name, flag] : {std::pair<const char *, bool *>{"lazy", &lazy},
                              std::pair<const char *, bool *>{"drop_none", &drop_none}}) {
      PyObject *l = PyDict_GetItemString(rest, name); // borrowed
      if (l != nullptr) {
        int t = PyObject_IsTrue(l);
        if (t < 0 || PyDict_DelItemString(rest, name) < 0) {
          Py_DECREF(rest);
          return nullptr;
        }
        *flag = t != 0;
      }
    }
  }
  PyObject *tail = PyTuple_GetSlice(args, 1, PyTuple_GET_SIZE(args));
  if (tail == nullptr) {
    Py_XDECREF(rest);
    return nullptr;
  }
  PyObject *r = stream_or_list(tail, rest, lazy, fn, true, true, drop_none);
  Py_DECREF(tail);
  Py_XDECREF(rest);
  return r;
}

// ---------------------------------------------------------------------------
// dumpb_many(records, /, default=None, option=None, *, threads=None): the
// records as NDJSON, each as dumpb writes it, followed by a newline. With
// threads (free-threaded Python), chunks of records are encoded at once.
// ---------------------------------------------------------------------------

// Encodes items [a, b) into e.out, one per line. Returns b, or the index of
// the record that failed, with the exception set.
size_t encode_lines(OrjsonEncoder &e, PyObject *const *items, size_t a, size_t b) {
  for (size_t i = a; i < b; i++) {
    size_t mark = e.out.len;
    e.depth = e.default_calls = 0;
#ifndef Py_GIL_DISABLED
    e.borrowed = true;
#endif
    int rc = e.encode(items[i]);
    if (rc < 0 && e.restart) { // Python code may run: again, without borrowing
      e.borrowed = e.restart = false;
      e.out.len = mark;
      e.depth = e.default_calls = 0;
      rc = e.encode(items[i]);
    }
    if (rc < 0) {
      return i;
    }
    e.out.push_back('\n');
  }
  return b;
}

#ifdef Py_GIL_DISABLED
struct DumpRun : PoolTask {
  PyObject *const *items;
  PyObject *dflt; // borrowed, or nullptr
  unsigned long opts;
  std::vector<size_t> bounds; // chunk i is items [bounds[i], bounds[i + 1])
  struct Chunk {
    std::unique_ptr<OrjsonEncoder> e; // its output
    PyObject *type = nullptr, *value = nullptr, *tb = nullptr; // its error
  };
  std::vector<Chunk> chunks;
  std::atomic<size_t> next{0};
  std::atomic<size_t> first_failure{SIZE_MAX};
  // Output of the chunks done so far, to size the buffers of the next ones
  // (growing a buffer copies it).
  std::atomic<size_t> done_bytes{0};
  std::atomic<size_t> done_records{0};

  // On an attached thread.
  void run_chunk(size_t i) {
    Chunk &c = chunks[i];
    bool failed;
    try {
      c.e.reset(new OrjsonEncoder()); // uses this thread's key cache
      c.e->default_fn = dflt;
      c.e->opts = opts;
      size_t records = bounds[i + 1] - bounds[i];
      size_t seen = done_records.load(std::memory_order_relaxed);
      if (seen > 0) {
        size_t per_record = done_bytes.load(std::memory_order_relaxed) / seen + 1;
        c.e->out.reserve(per_record * records + per_record * records / 8);
      }
      failed = encode_lines(*c.e, items, bounds[i], bounds[i + 1]) < bounds[i + 1];
      if (!failed) {
        done_bytes.fetch_add(c.e->out.len, std::memory_order_relaxed);
        done_records.fetch_add(records, std::memory_order_relaxed);
      }
    } catch (const std::bad_alloc &) {
      PyErr_NoMemory();
      failed = true;
    }
    if (failed) {
      PyErr_Fetch(&c.type, &c.value, &c.tb);
      size_t f = first_failure.load();
      while (i < f && !first_failure.compare_exchange_weak(f, i)) {
      }
    }
  }

  void work() override {
    for (;;) {
      size_t i = next.fetch_add(1);
      if (i >= chunks.size() || i > first_failure.load()) {
        return;
      }
      run_chunk(i);
      Py_BEGIN_ALLOW_THREADS
      Py_END_ALLOW_THREADS
    }
  }
};

// Copies the output of each chunk into place, on several threads too (one
// thread copies about 10 GB/s).
struct CopyRun : PoolTask {
  DumpRun *run;
  char *dst;
  std::vector<size_t> offsets;
  std::atomic<size_t> next{0};

  void work() override {
    for (;;) {
      size_t i = next.fetch_add(1);
      if (i >= run->chunks.size()) {
        return;
      }
      const OutBuf &o = run->chunks[i].e->out;
      memcpy(dst + offsets[i], o.buf, o.len);
    }
  }
};

// The records on several threads, or nullptr with an exception.
PyObject *dumpb_many_threads(PyObject *const *items, size_t n, PyObject *dflt,
                             unsigned long opts, size_t threads) {
  DumpRun run;
  run.items = items;
  run.dflt = dflt;
  run.opts = opts;
  size_t nchunks = std::min(threads * 8, n);
  for (size_t k = 0; k <= nchunks; k++) {
    run.bounds.push_back(n * k / nchunks);
  }
  run.chunks.resize(nchunks);
  run_on_pool(&run, std::min(threads, nchunks));
  size_t f = run.first_failure.load();
  PyObject *result = nullptr;
  if (f == SIZE_MAX) {
    CopyRun copy;
    copy.run = &run;
    size_t total = 0;
    for (auto &c : run.chunks) {
      copy.offsets.push_back(total);
      total += c.e->out.len;
    }
    result = PyBytes_FromStringAndSize(nullptr, Py_ssize_t(total));
    if (result != nullptr) {
      copy.dst = PyBytes_AS_STRING(result);
      run_on_pool(&copy, std::min(threads, nchunks));
    }
  }
  // The error of the first record that failed, as without threads.
  for (size_t i = 0; i < run.chunks.size(); i++) {
    DumpRun::Chunk &c = run.chunks[i];
    if (i == f) {
      PyErr_Restore(c.type, c.value, c.tb);
    } else {
      Py_XDECREF(c.type);
      Py_XDECREF(c.value);
      Py_XDECREF(c.tb);
    }
  }
  return result;
}
#endif

PyObject *dumpb_many(PyObject *, PyObject *args, PyObject *kwargs) {
  Py_ssize_t threads;
  bool given;
  PyObject *rest = take_threads(kwargs, &threads, &given);
  if (rest == nullptr && PyErr_Occurred()) {
    return nullptr;
  }
  static const char *kwlist[] = {"", "default", "option", nullptr};
  PyObject *records, *dflt = nullptr, *option = nullptr;
  int ok = PyArg_ParseTupleAndKeywords(args, rest, "O|OO:dumpb_many",
                                       const_cast<char **>(kwlist), &records, &dflt, &option);
  Py_XDECREF(rest);
  unsigned long opts;
  if (!ok || !orjson_options(option, &opts)) {
    return nullptr;
  }
  if (opts & OPT_INDENT_2) {
    PyErr_SetString(PyExc_ValueError, "dumpb_many writes one record per line: OPT_INDENT_2 is not supported");
    return nullptr;
  }
  // A snapshot of the records (a list could change while we encode it).
  PyObject *tuple = PySequence_Tuple(records);
  if (tuple == nullptr) {
    return nullptr;
  }
  PyObject *const *items = &PyTuple_GET_ITEM(tuple, 0);
  size_t n = size_t(PyTuple_GET_SIZE(tuple));
  PyObject *result = nullptr;
#ifdef Py_GIL_DISABLED
  if (given && threads > 1 && n > 1) {
    result = dumpb_many_threads(items, n, dflt, opts, size_t(threads));
    Py_DECREF(tuple);
    return result;
  }
#else
  (void)given;
#endif
  OrjsonEncoder e;
  e.default_fn = dflt;
  e.opts = opts;
  try {
    if (encode_lines(e, items, 0, n) == n) {
      result = e.out.take_bytes();
    }
  } catch (const std::bad_alloc &) {
    PyErr_NoMemory();
  }
  Py_DECREF(tuple);
  return result;
}

// ---------------------------------------------------------------------------
// Arrow: loads_arrow(data) and load_arrow_file(path) read NDJSON into Arrow
// record batches, dumpb_arrow(table) writes Arrow data as NDJSON. Arrow data
// goes in and out through the Arrow PyCapsule interface (__arrow_c_stream__,
// __arrow_c_schema__, __arrow_c_array__), so that pyarrow, polars, DuckDB...
// take it without a copy. simdjson_arrow does the work, without the GIL, on
// threads of its own.
// ---------------------------------------------------------------------------
PyTypeObject *ArrowStreamType = nullptr;

// The result of loads_arrow: record batches, handed over once.
struct ArrowStreamObject {
  PyObject_HEAD
  simdjson_arrow::field *schema;
  std::vector<ArrowArray> *batches; // nullptr once handed over
};

void arrow_stream_dealloc(PyObject *self) {
  ArrowStreamObject *s = reinterpret_cast<ArrowStreamObject *>(self);
  PyTypeObject *tp = Py_TYPE(self);
  if (s->batches != nullptr) {
    for (ArrowArray &b : *s->batches) {
      b.release(&b);
    }
    delete s->batches;
  }
  delete s->schema;
  PyObject_Free(self);
  Py_DECREF(tp);
}

void release_schema_capsule(PyObject *capsule) {
  auto *schema = static_cast<ArrowSchema *>(PyCapsule_GetPointer(capsule, "arrow_schema"));
  if (schema != nullptr && schema->release != nullptr) {
    schema->release(schema);
  }
  delete schema;
}

void release_stream_capsule(PyObject *capsule) {
  auto *stream =
      static_cast<ArrowArrayStream *>(PyCapsule_GetPointer(capsule, "arrow_array_stream"));
  if (stream != nullptr && stream->release != nullptr) {
    stream->release(stream);
  }
  delete stream;
}

// __arrow_c_schema__(): the schema of the records, as a capsule.
PyObject *arrow_stream_schema(PyObject *self, PyObject *) {
  ArrowStreamObject *s = reinterpret_cast<ArrowStreamObject *>(self);
  auto *schema = new (std::nothrow) ArrowSchema();
  if (schema == nullptr) {
    return PyErr_NoMemory();
  }
  simdjson_arrow::status st = simdjson_arrow::export_schema(*s->schema, schema);
  if (!st.ok()) {
    delete schema;
    PyErr_SetString(PyExc_ValueError, st.message.c_str());
    return nullptr;
  }
  PyObject *capsule = PyCapsule_New(schema, "arrow_schema", release_schema_capsule);
  if (capsule == nullptr) {
    schema->release(schema);
    delete schema;
  }
  return capsule;
}

// __arrow_c_stream__(requested_schema=None): the record batches, as a
// capsule. The batches are handed over: a second call raises ValueError. We
// cannot cast: requested_schema must be None or a schema capsule, which we
// ignore, as the interface allows (the consumer checks the schema it gets).
PyObject *arrow_stream_stream(PyObject *self, PyObject *args, PyObject *kwargs) {
  static const char *kwlist[] = {"requested_schema", nullptr};
  PyObject *requested = nullptr;
  if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O:__arrow_c_stream__",
                                   const_cast<char **>(kwlist), &requested)) {
    return nullptr;
  }
  if (requested != nullptr && requested != Py_None &&
      !PyCapsule_IsValid(requested, "arrow_schema")) {
    PyErr_Format(PyExc_TypeError,
                 "requested_schema must be None or an arrow_schema capsule, not %.200s",
                 Py_TYPE(requested)->tp_name);
    return nullptr;
  }
  ArrowStreamObject *s = reinterpret_cast<ArrowStreamObject *>(self);
  auto *stream = new (std::nothrow) ArrowArrayStream();
  if (stream == nullptr) {
    return PyErr_NoMemory();
  }
  std::vector<ArrowArray> *batches;
  Py_BEGIN_CRITICAL_SECTION(self);
  batches = s->batches;
  s->batches = nullptr;
  Py_END_CRITICAL_SECTION();
  if (batches == nullptr) {
    delete stream;
    PyErr_SetString(PyExc_ValueError,
                    "the record batches of this stream were already taken: read the "
                    "JSON again to get them once more");
    return nullptr;
  }
  try {
    simdjson_arrow::make_stream(*s->schema, std::move(*batches), stream);
  } catch (const std::bad_alloc &) {
    for (ArrowArray &b : *batches) {
      b.release(&b);
    }
    delete batches;
    delete stream;
    return PyErr_NoMemory();
  }
  delete batches;
  PyObject *capsule = PyCapsule_New(stream, "arrow_array_stream", release_stream_capsule);
  if (capsule == nullptr) {
    stream->release(stream);
    delete stream;
  }
  return capsule;
}

// The number of records (rows), before the batches are taken.
PyObject *arrow_stream_num_rows(PyObject *self, void *) {
  ArrowStreamObject *s = reinterpret_cast<ArrowStreamObject *>(self);
  int64_t rows = 0;
  Py_BEGIN_CRITICAL_SECTION(self);
  if (s->batches != nullptr) {
    for (const ArrowArray &b : *s->batches) {
      rows += b.length;
    }
  } else {
    rows = -1;
  }
  Py_END_CRITICAL_SECTION();
  if (rows < 0) {
    Py_RETURN_NONE;
  }
  return PyLong_FromLongLong(rows);
}

PyMethodDef arrow_stream_methods[] = {
    {"__arrow_c_schema__", arrow_stream_schema, METH_NOARGS,
     "The schema of the records, as an Arrow PyCapsule."},
    {"__arrow_c_stream__",
     reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(arrow_stream_stream)),
     METH_VARARGS | METH_KEYWORDS,
     "The record batches, as an Arrow PyCapsule (once)."},
    {nullptr, nullptr, 0, nullptr},
};

PyGetSetDef arrow_stream_getset[] = {
    {"num_rows", arrow_stream_num_rows, nullptr,
     "The number of records, or None once the batches are taken.", nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

PyType_Slot arrow_stream_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void *>(arrow_stream_dealloc)},
    {Py_tp_methods, arrow_stream_methods},
    {Py_tp_getset, arrow_stream_getset},
    {Py_tp_doc, const_cast<char *>(
                    "Record batches read by loads_arrow, for any library that takes the "
                    "Arrow PyCapsule interface: pyarrow.table(s), polars.DataFrame(s)...")},
    {0, nullptr},
};

PyType_Spec arrow_stream_spec = {
    "fastsimdjson.ArrowStream", sizeof(ArrowStreamObject), 0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION, arrow_stream_slots,
};

// Calls obj.<method>() and returns the pointer of the capsule it returns.
// *owner gets the capsule (a new reference), which owns the pointer.
void *capsule_of(PyObject *obj, const char *method, const char *name, PyObject **owner) {
  *owner = PyObject_CallMethod(obj, method, nullptr);
  if (*owner == nullptr) {
    return nullptr;
  }
  void *p = PyCapsule_GetPointer(*owner, name);
  if (p == nullptr) {
    Py_CLEAR(*owner);
  }
  return p;
}

// The schema given to loads_arrow: an object with __arrow_c_schema__ (a
// pyarrow.Schema...) or an "arrow_schema" capsule.
bool arrow_schema_argument(PyObject *arg, simdjson_arrow::field *out) {
  PyObject *owner = nullptr;
  const ArrowSchema *schema;
  if (PyCapsule_CheckExact(arg)) {
    schema = static_cast<const ArrowSchema *>(PyCapsule_GetPointer(arg, "arrow_schema"));
  } else if (PyObject_HasAttrString(arg, "__arrow_c_schema__")) {
    schema = static_cast<const ArrowSchema *>(
        capsule_of(arg, "__arrow_c_schema__", "arrow_schema", &owner));
  } else {
    PyErr_Format(PyExc_TypeError,
                 "schema must support the Arrow PyCapsule interface (__arrow_c_schema__), "
                 "like a pyarrow.Schema, not %.200s",
                 Py_TYPE(arg)->tp_name);
    return false;
  }
  if (schema == nullptr) {
    return false;
  }
  simdjson_arrow::status st;
  try {
    st = simdjson_arrow::import_schema(schema, out);
  } catch (const std::bad_alloc &) {
    st.message = "out of memory";
  }
  Py_XDECREF(owner);
  if (!st.ok()) {
    PyErr_Format(PyExc_ValueError, "unsupported schema: %s", st.message.c_str());
    return false;
  }
  return true;
}

struct ArrowReadArguments {
  simdjson_arrow::field schema;
  bool infer = true;
  simdjson_arrow::ndjson_options options;
};

// Parses the arguments of loads_arrow and load_arrow_file, but the first.
// *first gets the first argument (borrowed).
bool arrow_read_arguments(const char *function, PyObject *args, PyObject *kwargs,
                          PyObject **first, ArrowReadArguments *out) {
  Py_ssize_t threads;
  bool given;
  PyObject *rest = take_threads(kwargs, &threads, &given);
  if (rest == nullptr && PyErr_Occurred()) {
    return false;
  }
  static const char *kwlist[] = {"",           "schema", "block_size", "error_on_unknown_fields",
                                 "validate_skipped", nullptr};
  PyObject *schema = Py_None;
  Py_ssize_t block_size = Py_ssize_t(out->options.block_size);
  int error_on_unknown_fields = 0, validate_skipped = 1;
  std::string format = std::string("O|O$npp:") + function;
  int ok = PyArg_ParseTupleAndKeywords(args, rest, format.c_str(),
                                       const_cast<char **>(kwlist), first, &schema,
                                       &block_size, &error_on_unknown_fields,
                                       &validate_skipped);
  Py_XDECREF(rest);
  if (!ok) {
    return false;
  }
  if (block_size <= 0) {
    PyErr_SetString(PyExc_ValueError, "block_size must be positive");
    return false;
  }
  out->options.block_size = size_t(block_size);
  out->options.threads = given ? size_t(threads) : 1;
  out->options.error_on_unknown_fields = error_on_unknown_fields != 0;
  out->options.validate_skipped = validate_skipped != 0;
  if (schema != Py_None) {
    out->infer = false;
    return arrow_schema_argument(schema, &out->schema);
  }
  return true;
}

// Reads json[0, length) (without padding) into a new ArrowStream, without the
// GIL.
PyObject *read_arrow(const char *json, size_t length, ArrowReadArguments &a) {
  auto *batches = new (std::nothrow) std::vector<ArrowArray>();
  auto *schema = new (std::nothrow) simdjson_arrow::field(std::move(a.schema));
  if (batches == nullptr || schema == nullptr) {
    delete batches;
    delete schema;
    return PyErr_NoMemory();
  }
  simdjson_arrow::status st;
  Py_BEGIN_ALLOW_THREADS
  try {
    st = a.infer ? simdjson_arrow::read_ndjson(json, length, schema, batches, a.options)
                 : simdjson_arrow::read_ndjson(*schema, json, length, batches, a.options);
  } catch (const std::bad_alloc &) {
    st.message = "out of memory";
  }
  Py_END_ALLOW_THREADS
  if (!st.ok()) {
    for (ArrowArray &b : *batches) {
      b.release(&b);
    }
    delete batches;
    delete schema;
    if (st.message == "out of memory") {
      return PyErr_NoMemory();
    }
    PyErr_SetString(PyExc_ValueError, st.message.c_str());
    return nullptr;
  }
  ArrowStreamObject *s = PyObject_New(ArrowStreamObject, ArrowStreamType);
  if (s == nullptr) {
    for (ArrowArray &b : *batches) {
      b.release(&b);
    }
    delete batches;
    delete schema;
    return nullptr;
  }
  s->schema = schema;
  s->batches = batches;
  return reinterpret_cast<PyObject *>(s);
}

// An ArrowStream of the batches (released on error).
PyObject *new_arrow_stream(simdjson_arrow::field &&schema, std::vector<ArrowArray> &&batches) {
  auto *b = new (std::nothrow) std::vector<ArrowArray>();
  auto *f = new (std::nothrow) simdjson_arrow::field();
  ArrowStreamObject *s = nullptr;
  if (b != nullptr && f != nullptr) {
    s = PyObject_New(ArrowStreamObject, ArrowStreamType);
  }
  if (s == nullptr) {
    for (ArrowArray &a : batches) {
      a.release(&a);
    }
    delete b;
    delete f;
    return PyErr_Occurred() ? nullptr : PyErr_NoMemory();
  }
  b->swap(batches);
  *f = std::move(schema);
  s->schema = f;
  s->batches = b;
  return reinterpret_cast<PyObject *>(s);
}

// NDJSON in zstd frames, read in a single pass: simdjson_arrow's threads
// each take a block of frames of about block_size bytes (compressed.h),
// decompress it into a buffer of their own and read it at once, into one
// batch. With an inferred schema, each block infers its own and
// simdjson_arrow merges them. Returns the ArrowStream; or nullptr, without
// an exception, when the data is not for this path (a single block, a record
// across two blocks, an error): the caller then decompresses it all and
// reads it, for the same results and errors.
PyObject *read_arrow_frames(const char *in, size_t n, ArrowReadArguments &a) {
  compressed::Blocks blocks;
  if (!compressed::plan_blocks(in, n, a.options.block_size, blocks) || blocks.count() < 2) {
    return nullptr;
  }
  std::vector<ArrowArray> batches;
  simdjson_arrow::field schema;
  simdjson_arrow::status st;
  Py_BEGIN_ALLOW_THREADS
  try {
    compressed::BlockSource source(in, blocks, a.options.threads);
    simdjson_arrow::ndjson_blocks nb;
    nb.count = blocks.count();
    nb.get = [&](size_t w, size_t b, simdjson::padded_string_view *out) {
      const char *data;
      size_t size;
      const char *e = source.get(w, b, simdjson::SIMDJSON_PADDING, &data, &size);
      if (e != nullptr) {
        return simdjson_arrow::status{e};
      }
      *out = simdjson::padded_string_view(data, size, size + simdjson::SIMDJSON_PADDING);
      return simdjson_arrow::status{};
    };
    st = a.infer ? simdjson_arrow::read_ndjson(nb, &schema, &batches, a.options)
                 : simdjson_arrow::read_ndjson(a.schema, nb, &batches, a.options);
  } catch (const std::bad_alloc &) {
    st.message = "out of memory";
  }
  Py_END_ALLOW_THREADS
  if (!st.ok()) { // simdjson_arrow released the batches
    return nullptr;
  }
  return new_arrow_stream(a.infer ? std::move(schema) : simdjson_arrow::field(a.schema),
                          std::move(batches));
}

// Reads the bytes of data (any contiguous buffer, or a str) into an
// ArrowStream. The buffer is held (a bytearray cannot be resized) while we
// read it without the GIL. We read a copy of a bytearray or a memoryview,
// whose bytes another thread could change meanwhile.
PyObject *read_arrow_input(PyObject *data, ArrowReadArguments &a) {
  if (input_codec(data) == compressed::codec::zstd) {
    // A single pass over the frames, if the data allows it. bytes and an mmap
    // are read in place; a bytearray or a memoryview could change meanwhile.
    PyObject *source = PyByteArray_Check(data) || PyMemoryView_Check(data)
                           ? PyBytes_FromObject(data)
                           : Py_NewRef(data);
    if (source == nullptr) {
      return nullptr;
    }
    Py_buffer view;
    if (PyObject_GetBuffer(source, &view, PyBUF_SIMPLE) < 0) {
      Py_DECREF(source);
      return nullptr;
    }
    PyObject *r = read_arrow_frames(static_cast<const char *>(view.buf), size_t(view.len), a);
    PyBuffer_Release(&view);
    Py_DECREF(source);
    if (r != nullptr || PyErr_Occurred()) {
      return r;
    }
  }
  if (input_codec(data) != compressed::codec::none) {
    PyObject *d = decompressed_input(data, a.options.threads);
    if (d == nullptr) {
      return nullptr;
    }
    PyObject *r = read_arrow(PyBytes_AS_STRING(d), size_t(PyBytes_GET_SIZE(d)), a);
    Py_DECREF(d);
    return r;
  }
  if (PyUnicode_Check(data)) {
    Py_ssize_t len;
    const char *s = PyUnicode_AsUTF8AndSize(data, &len);
    if (s == nullptr) {
      return nullptr;
    }
    return read_arrow(s, size_t(len), a);
  }
  if (!PyObject_CheckBuffer(data)) {
    PyErr_Format(PyExc_TypeError,
                 "Input must be bytes, bytearray, memoryview, or str, not %.200s",
                 Py_TYPE(data)->tp_name);
    return nullptr;
  }
  if (PyByteArray_Check(data) || PyMemoryView_Check(data)) {
    PyObject *copy = PyBytes_FromObject(data);
    if (copy == nullptr) {
      return nullptr;
    }
    PyObject *r = read_arrow(PyBytes_AS_STRING(copy), size_t(PyBytes_GET_SIZE(copy)), a);
    Py_DECREF(copy);
    return r;
  }
  Py_buffer view;
  if (PyObject_GetBuffer(data, &view, PyBUF_SIMPLE) < 0) {
    return nullptr;
  }
  PyObject *r = read_arrow(static_cast<const char *>(view.buf), size_t(view.len), a);
  PyBuffer_Release(&view);
  return r;
}

PyObject *loads_arrow(PyObject *, PyObject *args, PyObject *kwargs) {
  ArrowReadArguments a;
  PyObject *data;
  if (!arrow_read_arguments("loads_arrow", args, kwargs, &data, &a)) {
    return nullptr;
  }
  return read_arrow_input(data, a);
}

PyObject *mmap_mmap = nullptr; // mmap.mmap, set when the module loads
PyObject *mmap_ACCESS_READ = nullptr;

// The file at path, mapped in memory (an mmap object), or b"" if it is empty:
// the threads that read it load its pages, instead of one thread copying it.
PyObject *map_file(PyObject *path) {
  PyObject *f = PyObject_CallFunction(io_open, "Os", path, "rb");
  if (f == nullptr) {
    return nullptr;
  }
  PyObject *mapped = nullptr;
  PyObject *fileno = PyObject_CallMethod(f, "fileno", nullptr);
  PyObject *size = PyObject_CallMethod(f, "seek", "ii", 0, 2);
  if (fileno != nullptr && size != nullptr) {
    if (PyObject_IsTrue(size)) {
      PyObject *args = Py_BuildValue("(Oi)", fileno, 0);
      PyObject *kwargs = Py_BuildValue("{sO}", "access", mmap_ACCESS_READ);
      if (args != nullptr && kwargs != nullptr) {
        mapped = PyObject_Call(mmap_mmap, args, kwargs);
      }
      Py_XDECREF(args);
      Py_XDECREF(kwargs);
    } else {
      mapped = PyBytes_FromStringAndSize(nullptr, 0); // mmap cannot map an empty file
    }
  }
  Py_XDECREF(fileno);
  Py_XDECREF(size);
  PyObject *r = PyObject_CallMethod(f, "close", nullptr); // the mapping stays valid
  Py_DECREF(f);
  if (r == nullptr) {
    Py_XDECREF(mapped);
    return nullptr;
  }
  Py_DECREF(r);
  return mapped;
}

PyObject *load_arrow_file(PyObject *, PyObject *args, PyObject *kwargs) {
  ArrowReadArguments a;
  PyObject *path;
  if (!arrow_read_arguments("load_arrow_file", args, kwargs, &path, &a)) {
    return nullptr;
  }
  PyObject *mapped = map_file(path);
  if (mapped == nullptr) {
    return nullptr;
  }
  PyObject *r = read_arrow_input(mapped, a);
  if (!PyBytes_Check(mapped)) {
    PyObject *type, *value, *tb;
    PyErr_Fetch(&type, &value, &tb); // the error of the read, if any
    PyObject *c = PyObject_CallMethod(mapped, "close", nullptr);
    if (c == nullptr) {
      Py_CLEAR(r);
      Py_XDECREF(type);
      Py_XDECREF(value);
      Py_XDECREF(tb);
    } else {
      Py_DECREF(c);
      PyErr_Restore(type, value, tb);
    }
  }
  Py_DECREF(mapped);
  return r;
}

// The output of dumpb_arrow: a bytes object that the writer grows (taking
// the GIL, which it does not hold otherwise), handed over without a copy.
struct BytesAllocator {
  PyObject *bytes = nullptr;
  size_t capacity = 0;

  static char *reallocate(void *context, char *, size_t, size_t size) {
    BytesAllocator *self = static_cast<BytesAllocator *>(context);
    if (size > size_t(PY_SSIZE_T_MAX)) {
      return nullptr;
    }
    PyGILState_STATE gil = PyGILState_Ensure();
    if (self->bytes == nullptr) {
      self->bytes = PyBytes_FromStringAndSize(nullptr, Py_ssize_t(size));
    } else if (_PyBytes_Resize(&self->bytes, Py_ssize_t(size)) < 0) {
      self->bytes = nullptr;
    }
    char *p = nullptr;
    if (self->bytes == nullptr) {
      PyErr_Clear(); // the writer reports that it is out of memory
      self->capacity = 0;
    } else {
      p = PyBytes_AS_STRING(self->bytes);
      self->capacity = size;
    }
    PyGILState_Release(gil);
    return p;
  }
  static void deallocate(void *context, char *) {
    BytesAllocator *self = static_cast<BytesAllocator *>(context);
    PyGILState_STATE gil = PyGILState_Ensure();
    Py_CLEAR(self->bytes);
    PyGILState_Release(gil);
  }
  // The bytes object, cut to its first size bytes (after release).
  PyObject *take(size_t size) {
    if (size >= capacity / 2) {
      // At least half full: keep the allocation, as OutBuf does.
      Py_SET_SIZE(bytes, Py_ssize_t(size));
      PyBytes_AS_STRING(bytes)[size] = '\0';
    } else if (_PyBytes_Resize(&bytes, Py_ssize_t(size)) < 0) {
      bytes = nullptr;
      return nullptr;
    }
    PyObject *r = bytes;
    bytes = nullptr;
    return r;
  }
  ~BytesAllocator() { Py_XDECREF(bytes); }
};

// dumpb_arrow(data, *, write_nulls=True, threads=None): data (an object with
// __arrow_c_stream__ or __arrow_c_array__) as NDJSON bytes.
PyObject *dumpb_arrow(PyObject *, PyObject *args, PyObject *kwargs) {
  Py_ssize_t threads;
  bool given;
  PyObject *rest = take_threads(kwargs, &threads, &given);
  if (rest == nullptr && PyErr_Occurred()) {
    return nullptr;
  }
  static const char *kwlist[] = {"", "write_nulls", nullptr};
  PyObject *data;
  int write_nulls = 1;
  int ok = PyArg_ParseTupleAndKeywords(args, rest, "O|$p:dumpb_arrow",
                                       const_cast<char **>(kwlist), &data, &write_nulls);
  Py_XDECREF(rest);
  if (!ok) {
    return nullptr;
  }
  simdjson_arrow::ndjson_write_options options;
  options.write_nulls = write_nulls != 0;
  options.threads = given ? size_t(threads) : 1;
  // A stream we take over, or a schema and a batch that their capsules own.
  ArrowArrayStream stream{};
  const ArrowSchema *schema = nullptr;
  const ArrowArray *batch = nullptr;
  PyObject *owner = nullptr;
  if (PyObject_HasAttrString(data, "__arrow_c_stream__")) {
    auto *p = static_cast<ArrowArrayStream *>(
        capsule_of(data, "__arrow_c_stream__", "arrow_array_stream", &owner));
    if (p == nullptr) {
      return nullptr;
    }
    if (p->release == nullptr) {
      Py_DECREF(owner);
      PyErr_SetString(PyExc_ValueError, "the Arrow stream was released");
      return nullptr;
    }
    stream = *p; // we move the stream out of its capsule
    p->release = nullptr;
    Py_CLEAR(owner);
  } else if (PyObject_HasAttrString(data, "__arrow_c_array__")) {
    owner = PyObject_CallMethod(data, "__arrow_c_array__", nullptr);
    if (owner == nullptr) {
      return nullptr;
    }
    if (!PyTuple_Check(owner) || PyTuple_GET_SIZE(owner) != 2) {
      Py_DECREF(owner);
      PyErr_SetString(PyExc_TypeError, "__arrow_c_array__ must return a pair of capsules");
      return nullptr;
    }
    schema = static_cast<const ArrowSchema *>(
        PyCapsule_GetPointer(PyTuple_GET_ITEM(owner, 0), "arrow_schema"));
    batch = static_cast<const ArrowArray *>(
        schema ? PyCapsule_GetPointer(PyTuple_GET_ITEM(owner, 1), "arrow_array") : nullptr);
    if (batch == nullptr) {
      Py_DECREF(owner);
      return nullptr;
    }
  } else {
    PyErr_Format(PyExc_TypeError,
                 "dumpb_arrow takes Arrow data (an object with __arrow_c_stream__ or "
                 "__arrow_c_array__: a pyarrow.Table, a polars.DataFrame...), not %.200s",
                 Py_TYPE(data)->tp_name);
    return nullptr;
  }
  BytesAllocator bytes;
  simdjson_arrow::ndjson_allocator allocator{BytesAllocator::reallocate,
                                             BytesAllocator::deallocate, &bytes};
  simdjson_arrow::status st;
  size_t size = 0;
  bool released = false;
  bool handed = false; // write(&stream) releases the stream
  Py_BEGIN_ALLOW_THREADS
  try {
    simdjson_arrow::ndjson_writer writer(options, allocator);
    handed = true;
    st = batch != nullptr ? writer.write(schema, batch) : writer.write(&stream);
    if (st.ok()) {
      writer.release(&size);
      released = true;
    }
  } catch (const std::bad_alloc &) {
    st.message = "out of memory";
  }
  if (!handed && stream.release != nullptr) {
    stream.release(&stream);
  }
  Py_END_ALLOW_THREADS
  Py_XDECREF(owner);
  if (!st.ok() || !released) {
    if (st.message == "out of memory") {
      return PyErr_NoMemory();
    }
    PyErr_SetString(PyExc_ValueError, st.message.c_str());
    return nullptr;
  }
  return bytes.take(size);
}

// ---------------------------------------------------------------------------
// MessagePack: json_to_msgpack(data) converts JSON (a document, or NDJSON) to
// MessagePack, msgpack_to_json(data) converts MessagePack (a value, or a
// sequence of values) to JSON. simdjson_msgpack does the work, without the
// GIL, on several threads if asked, into a bytes object (BytesAllocator: no
// final copy). No Python object is made from the data.
// ---------------------------------------------------------------------------

// The bytes of data (any contiguous buffer, or a str with text), read without
// the GIL. bytes and str cannot change, so we read them in place. Any other
// buffer (bytearray, memoryview, array...) could be written by another thread
// meanwhile: we copy it first, with the padding simdjson reads past the end.
struct InputBytes {
  simdjson::padded_string copy;
  const char *data = nullptr;
  size_t size = 0;
  bool padded = false;  // data is followed by SIMDJSON_PADDING bytes we own

  bool get(PyObject *o, bool text) {
    if (text && PyUnicode_Check(o)) {
      Py_ssize_t len;
      data = PyUnicode_AsUTF8AndSize(o, &len);
      size = size_t(len);
      return data != nullptr;
    }
    if (PyBytes_Check(o)) {
      data = PyBytes_AS_STRING(o);
      size = size_t(PyBytes_GET_SIZE(o));
      return true;
    }
    if (!PyObject_CheckBuffer(o)) {
      PyErr_Format(PyExc_TypeError,
                   text ? "Input must be bytes, bytearray, memoryview, or str, not %.200s"
                        : "Input must be bytes, bytearray or memoryview, not %.200s",
                   Py_TYPE(o)->tp_name);
      return false;
    }
    Py_buffer view;
    if (PyObject_GetBuffer(o, &view, PyBUF_SIMPLE) < 0) {
      return false;
    }
    copy = simdjson::padded_string(static_cast<const char *>(view.buf), size_t(view.len));
    PyBuffer_Release(&view);
    if (copy.data() == nullptr) {
      PyErr_NoMemory();
      return false;
    }
    data = copy.data();
    size = copy.size();
    padded = true;
    return true;
  }
};

// The result of a writer: the bytes object, or ValueError (MemoryError).
PyObject *msgpack_result(const simdjson_msgpack::status &st, bool released, BytesAllocator &bytes,
                         size_t size) {
  if (!st.ok() || !released) {
    if (st.message == "out of memory") {
      return PyErr_NoMemory();
    }
    PyErr_SetString(PyExc_ValueError, st.message.c_str());
    return nullptr;
  }
  return bytes.take(size);
}

// NDJSON in zstd frames to MessagePack in a single pass: simdjson_msgpack's
// threads each take a block of frames (as read_arrow_frames), decompress it
// and convert it at once, and write the output in order, in place, into the
// bytes object. Returns nullptr, without an exception, when the data is not
// for this path (as read_arrow_frames).
PyObject *msgpack_frames(const char *in, size_t n, const simdjson_msgpack::msgpack_options &options) {
  compressed::Blocks blocks;
  if (!compressed::plan_blocks(in, n, options.block_size, blocks) || blocks.count() < 2) {
    return nullptr;
  }
  BytesAllocator bytes;
  const simdjson_msgpack::allocator allocator{BytesAllocator::reallocate,
                                              BytesAllocator::deallocate, &bytes};
  simdjson_msgpack::status st;
  size_t size = 0;
  bool released = false;
  Py_BEGIN_ALLOW_THREADS
  try {
    compressed::BlockSource source(in, blocks, options.threads);
    simdjson_msgpack::ndjson_blocks nb;
    nb.count = blocks.count();
    // MessagePack is seldom larger than its JSON: one allocation, usually.
    nb.size_hint = source.size_hint();
    nb.get = [&](size_t w, size_t b, simdjson::padded_string_view *out) {
      const char *data;
      size_t size;
      const char *e = source.get(w, b, simdjson::SIMDJSON_PADDING, &data, &size);
      if (e != nullptr) {
        return simdjson_msgpack::status{e};
      }
      *out = simdjson::padded_string_view(data, size, size + simdjson::SIMDJSON_PADDING);
      return simdjson_msgpack::status{};
    };
    simdjson_msgpack::msgpack_writer writer(options, allocator);
    st = writer.write_ndjson(nb);
    if (st.ok()) {
      // Null when the allocator cannot shrink the buffer (it is then lost).
      released = writer.release(&size) != nullptr;
      if (!released) {
        st.message = "out of memory";
      }
    }
  } catch (const std::bad_alloc &) {
    st.message = "out of memory";
  }
  Py_END_ALLOW_THREADS
  if (!st.ok()) {
    return nullptr;
  }
  return msgpack_result(st, released, bytes, size);
}

// json_to_msgpack(data, *, ndjson=False, threads=None)
PyObject *json_to_msgpack(PyObject *, PyObject *args, PyObject *kwargs) {
  Py_ssize_t threads;
  bool given;
  PyObject *rest = take_threads(kwargs, &threads, &given);
  if (rest == nullptr && PyErr_Occurred()) {
    return nullptr;
  }
  static const char *kwlist[] = {"", "ndjson", "block_size", nullptr};
  PyObject *data;
  int ndjson = 0;
  simdjson_msgpack::msgpack_options options;
  Py_ssize_t block_size = Py_ssize_t(options.block_size);
  int ok = PyArg_ParseTupleAndKeywords(args, rest, "O|$pn:json_to_msgpack",
                                       const_cast<char **>(kwlist), &data, &ndjson, &block_size);
  Py_XDECREF(rest);
  if (!ok) {
    return nullptr;
  }
  if (block_size <= 0) {
    PyErr_SetString(PyExc_ValueError, "block_size must be positive");
    return nullptr;
  }
  options.threads = given ? size_t(threads) : 1;
  options.block_size = size_t(block_size);
  OwnedRef decompressed;
  if (ndjson && input_codec(data) == compressed::codec::zstd) {
    // A single pass over the frames, if the data allows it (as loads_arrow).
    PyObject *source = PyByteArray_Check(data) || PyMemoryView_Check(data)
                           ? PyBytes_FromObject(data)
                           : Py_NewRef(data);
    if (source == nullptr) {
      return nullptr;
    }
    Py_buffer view;
    if (PyObject_GetBuffer(source, &view, PyBUF_SIMPLE) < 0) {
      Py_DECREF(source);
      return nullptr;
    }
    PyObject *r = msgpack_frames(static_cast<const char *>(view.buf), size_t(view.len), options);
    PyBuffer_Release(&view);
    Py_DECREF(source);
    if (r != nullptr || PyErr_Occurred()) {
      return r;
    }
  }
  if (input_codec(data) != compressed::codec::none) {
    decompressed.p = decompressed_input(data, options.threads);
    if (decompressed.p == nullptr) {
      return nullptr;
    }
    data = decompressed.p;
  }
  InputBytes in;
  if (!in.get(data, true)) {
    return nullptr;
  }
  BytesAllocator bytes;
  const simdjson_msgpack::allocator allocator{BytesAllocator::reallocate,
                                              BytesAllocator::deallocate, &bytes};
  simdjson_msgpack::status st;
  size_t size = 0;
  bool released = false;
  Py_BEGIN_ALLOW_THREADS
  try {
    simdjson_msgpack::msgpack_writer writer(options, allocator);
    if (!in.padded && needs_unpadded(in.data, in.size)) {
      // simdjson reads SIMDJSON_PADDING bytes past the end: the writer copies.
      st = ndjson ? writer.write_ndjson(in.data, in.size) : writer.write_json(in.data, in.size);
    } else {
      // The padding stays on the page of the last byte: we read in place.
      simdjson::padded_string_view json(in.data, in.size, in.size + simdjson::SIMDJSON_PADDING);
      st = ndjson ? writer.write_ndjson(json) : writer.write_json(json);
    }
    if (st.ok()) {
      // Null when the allocator cannot shrink the buffer (it is then lost).
      released = writer.release(&size) != nullptr;
      if (!released) {
        st.message = "out of memory";
      }
    }
  } catch (const std::bad_alloc &) {
    st.message = "out of memory";
  }
  Py_END_ALLOW_THREADS
  return msgpack_result(st, released, bytes, size);
}

// msgpack_to_json(data, *, stream=False, validate_utf8=True,
// binary_as_base64=True, ext_as_null=False, threads=None)
PyObject *msgpack_to_json(PyObject *, PyObject *args, PyObject *kwargs) {
  Py_ssize_t threads;
  bool given;
  PyObject *rest = take_threads(kwargs, &threads, &given);
  if (rest == nullptr && PyErr_Occurred()) {
    return nullptr;
  }
  static const char *kwlist[] = {"",           "stream",      "validate_utf8", "binary_as_base64",
                                 "ext_as_null", "block_size", nullptr};
  PyObject *data;
  int stream = 0, validate_utf8 = 1, binary_as_base64 = 1, ext_as_null = 0;
  simdjson_msgpack::json_options options;
  Py_ssize_t block_size = Py_ssize_t(options.block_size);
  int ok = PyArg_ParseTupleAndKeywords(args, rest, "O|$ppppn:msgpack_to_json",
                                       const_cast<char **>(kwlist), &data, &stream,
                                       &validate_utf8, &binary_as_base64, &ext_as_null,
                                       &block_size);
  Py_XDECREF(rest);
  if (!ok) {
    return nullptr;
  }
  if (block_size <= 0) {
    PyErr_SetString(PyExc_ValueError, "block_size must be positive");
    return nullptr;
  }
  options.validate_utf8 = validate_utf8 != 0;
  options.binary_as_base64 = binary_as_base64 != 0;
  options.ext = ext_as_null ? simdjson_msgpack::ext_policy::null : simdjson_msgpack::ext_policy::error;
  options.threads = given ? size_t(threads) : 1;
  options.block_size = size_t(block_size);
  InputBytes in;
  if (!in.get(data, false)) {
    return nullptr;
  }
  BytesAllocator bytes;
  const simdjson_msgpack::allocator allocator{BytesAllocator::reallocate,
                                              BytesAllocator::deallocate, &bytes};
  simdjson_msgpack::status st;
  size_t size = 0;
  bool released = false;
  Py_BEGIN_ALLOW_THREADS
  try {
    simdjson_msgpack::json_writer writer(options, allocator);
    st = stream ? writer.write_msgpack_stream(in.data, in.size)
                : writer.write_msgpack(in.data, in.size);
    if (st.ok()) {
      // Null when the allocator cannot shrink the buffer (it is then lost).
      released = writer.release(&size) != nullptr;
      if (!released) {
        st.message = "out of memory";
      }
    }
  } catch (const std::bad_alloc &) {
    st.message = "out of memory";
  }
  Py_END_ALLOW_THREADS
  return msgpack_result(st, released, bytes, size);
}

// ---------------------------------------------------------------------------
// minify(data): strip insignificant whitespace without parsing. simdjson's
// minifier copies every byte that is not ASCII whitespace outside a string.
// It does not validate the document. The one error it reports is an
// unterminated string. The output is at most as long as the input.
// ---------------------------------------------------------------------------

// JSONDecodeError for an unterminated string. The minifier does not report
// where the string started, so the position is the start of the document.
void raise_minify_error(PyObject *original, PyObject *copy, const char *msg) {
  PyObject *doc = nullptr;
  if (PyUnicode_Check(original)) {
    doc = Py_NewRef(original);
  } else {
    const char *s = nullptr;
    Py_ssize_t n = 0;
    PyObject *bytes = copy != nullptr ? copy : (PyBytes_Check(original) ? original : nullptr);
    if (bytes != nullptr) {
      s = PyBytes_AS_STRING(bytes);
      n = PyBytes_GET_SIZE(bytes);
    }
    doc = PyUnicode_DecodeUTF8(s, n, "replace");
  }
  if (doc == nullptr) {
    return;
  }
  PyObject *exc = PyObject_CallFunction(JSONDecodeError, "sOn", msg, doc, Py_ssize_t(0));
  Py_DECREF(doc);
  if (exc != nullptr) {
    PyErr_SetObject(JSONDecodeError, exc);
    Py_DECREF(exc);
  }
}

// bytes and str are immutable, so minify reads them in place. A bytearray or
// memoryview can be written by another thread once the GIL is released, so
// those are copied first.
PyObject *minify(PyObject *, PyObject *arg) {
  OwnedRef decompressed;
  if (input_codec(arg) != compressed::codec::none) {
    decompressed.p = decompressed_input(arg, 1);
    if (decompressed.p == nullptr) {
      return nullptr;
    }
    arg = decompressed.p;
  }
  const char *buf = nullptr;
  Py_ssize_t len = 0;
  PyObject *copy = nullptr;
  if (PyBytes_Check(arg)) {
    buf = PyBytes_AS_STRING(arg);
    len = PyBytes_GET_SIZE(arg);
  } else if (PyUnicode_Check(arg)) {
    buf = PyUnicode_AsUTF8AndSize(arg, &len);
    if (buf == nullptr) {
      return nullptr;
    }
  } else if (PyByteArray_Check(arg) || PyMemoryView_Check(arg)) {
    // As loads: a strided view is rejected before anything is copied.
    if (PyMemoryView_Check(arg) && !PyBuffer_IsContiguous(PyMemoryView_GET_BUFFER(arg), 'C')) {
      PyErr_SetString(PyExc_TypeError, "memoryview must be contiguous");
      return nullptr;
    }
    copy = PyBytes_FromObject(arg);
    if (copy == nullptr) {
      return nullptr;
    }
  } else {
    PyErr_Format(PyExc_TypeError,
                 "Input must be bytes, bytearray, memoryview, or str, not %.200s",
                 Py_TYPE(arg)->tp_name);
    return nullptr;
  }
  if (copy != nullptr) {
    buf = PyBytes_AS_STRING(copy);
    len = PyBytes_GET_SIZE(copy);
  }
  PyObject *out = PyBytes_FromStringAndSize(nullptr, len);
  if (out == nullptr) {
    Py_XDECREF(copy);
    return nullptr;
  }
  size_t dst_len = 0;
  simdjson::error_code err;
  Py_BEGIN_ALLOW_THREADS
  err = simdjson::minify(buf, size_t(len), PyBytes_AS_STRING(out), dst_len);
  Py_END_ALLOW_THREADS
  if (err) {
    Py_DECREF(out);
    raise_minify_error(arg, copy, simdjson::error_message(err));
    Py_XDECREF(copy);
    return nullptr;
  }
  Py_XDECREF(copy);
  if (dst_len != size_t(len) && _PyBytes_Resize(&out, Py_ssize_t(dst_len)) < 0) {
    return nullptr;
  }
  return out;
}

// Benchmarking helper: run simdjson without building Python objects.
PyObject *parse_only(PyObject *, PyObject *arg) {
  if (!PyBytes_Check(arg)) {
    PyErr_SetString(PyExc_TypeError, "bytes expected");
    return nullptr;
  }
  if (!ensure_parser()) {
    return nullptr;
  }
  const char *buf = PyBytes_AS_STRING(arg);
  size_t len = size_t(PyBytes_GET_SIZE(arg));
  auto err = parse_into(g_thread_parser.ptr->doc, buf, len);
  release_large_parser();
  return PyLong_FromLong(long(err));
}

PyObject *release(PyObject *, PyObject *) {
  release_thread_state();
#ifdef Py_GIL_DISABLED
  release_pool();
#endif
  Py_RETURN_NONE;
}

// --- Compressed output ---------------------------------------------------------

// The codec and level of compress=, level= (format=, level= for compress):
// false with an exception.
bool compress_options(PyObject *codec, PyObject *level, bool *zstd, int *lvl) {
  const char *name = PyUnicode_Check(codec) ? PyUnicode_AsUTF8(codec) : nullptr;
  if (name == nullptr || (strcmp(name, "zstd") != 0 && strcmp(name, "gzip") != 0)) {
    if (!PyErr_Occurred()) {
      PyErr_Format(PyExc_ValueError, "the compression must be 'zstd' or 'gzip', not %R", codec);
    }
    return false;
  }
  *zstd = name[0] == 'z';
  int lo = *zstd ? ZSTD_minCLevel() : 0, hi = *zstd ? ZSTD_maxCLevel() : 12;
  if (level == nullptr || level == Py_None) {
    *lvl = *zstd ? 3 : 6;
    return true;
  }
  if (!PyLong_Check(level) || PyBool_Check(level)) {
    PyErr_Format(PyExc_TypeError, "level must be an int, not %.200s", Py_TYPE(level)->tp_name);
    return false;
  }
  int overflow;
  long l = PyLong_AsLongAndOverflow(level, &overflow);
  if (l == -1 && PyErr_Occurred()) {
    return false;
  }
  if (overflow != 0 || l < lo || l > hi) {
    PyErr_Format(PyExc_ValueError, "the %s level must be from %d to %d", name, lo, hi);
    return false;
  }
  *lvl = int(l);
  return true;
}

// The input size of a frame (a gzip member) of compressed output.
constexpr size_t kFrameSize = 256 << 10;

bool frame_size_option(PyObject *v, size_t *out) {
  *out = kFrameSize;
  if (v == nullptr || v == Py_None) {
    return true;
  }
  Py_ssize_t n = PyNumber_AsSsize_t(v, PyExc_OverflowError);
  if (n == -1 && PyErr_Occurred()) {
    return false;
  }
  if (n < 1) {
    PyErr_SetString(PyExc_ValueError, "frame_size must be at least 1");
    return false;
  }
  *out = size_t(n);
  return true;
}

// compress(data, /, format="zstd", *, level=None, threads=None,
// frame_size=262144): data (bytes-like, or str as UTF-8) in zstd frames or
// gzip members of about frame_size bytes of whole lines, compressed on
// several threads with threads=.
PyObject *compress(PyObject *, PyObject *args, PyObject *kwargs) {
  Py_ssize_t threads;
  bool given;
  PyObject *rest = take_threads(kwargs, &threads, &given);
  if (rest == nullptr && PyErr_Occurred()) {
    return nullptr;
  }
  static const char *kwlist[] = {"", "format", "level", "frame_size", nullptr};
  PyObject *data, *format = nullptr, *level = Py_None, *fs = Py_None;
  int ok = PyArg_ParseTupleAndKeywords(args, rest, "O|O$OO:compress", const_cast<char **>(kwlist),
                                       &data, &format, &level, &fs);
  Py_XDECREF(rest);
  if (!ok) {
    return nullptr;
  }
  bool zstd;
  int lvl;
  size_t frame;
  PyObject *zname = nullptr;
  if (format == nullptr) {
    format = zname = PyUnicode_FromString("zstd");
    if (format == nullptr) {
      return nullptr;
    }
  }
  ok = compress_options(format, level, &zstd, &lvl) && frame_size_option(fs, &frame);
  Py_XDECREF(zname);
  if (!ok) {
    return nullptr;
  }
  size_t nthreads = given ? size_t(threads) : 1;
  if (PyUnicode_Check(data)) {
    Py_ssize_t n;
    const char *p = PyUnicode_AsUTF8AndSize(data, &n);
    if (p == nullptr) {
      return nullptr;
    }
    return compress_buffer(p, size_t(n), zstd, lvl, frame, nthreads);
  }
  Py_buffer view;
  if (PyObject_GetBuffer(data, &view, PyBUF_SIMPLE) < 0) {
    return nullptr;
  }
  if (!view.readonly) {
    // compress_buffer releases the GIL: another thread could change a
    // bytearray (or a writable memoryview) meanwhile. Compress a copy.
    PyObject *copy = PyBytes_FromStringAndSize(static_cast<const char *>(view.buf), view.len);
    PyBuffer_Release(&view);
    if (copy == nullptr) {
      return nullptr;
    }
    PyObject *r = compress_buffer(PyBytes_AS_STRING(copy), size_t(PyBytes_GET_SIZE(copy)), zstd,
                                  lvl, frame, nthreads);
    Py_DECREF(copy);
    return r;
  }
  PyObject *r = compress_buffer(static_cast<const char *>(view.buf), size_t(view.len), zstd, lvl,
                                frame, nthreads);
  PyBuffer_Release(&view);
  return r;
}

// f(args, kwargs), its bytes then compressed if kwargs has compress= (with
// level= and frame_size=), on the threads of threads=.
PyObject *with_compress(PyObject *(*f)(PyObject *, PyObject *, PyObject *), PyObject *self,
                        PyObject *args, PyObject *kwargs) {
  PyObject *codec = kwargs != nullptr ? PyDict_GetItemString(kwargs, "compress") : nullptr;
  PyObject *level = kwargs != nullptr ? PyDict_GetItemString(kwargs, "level") : nullptr;
  PyObject *fs = kwargs != nullptr ? PyDict_GetItemString(kwargs, "frame_size") : nullptr;
  if (codec == nullptr && level == nullptr && fs == nullptr) {
    return f(self, args, kwargs);
  }
  bool zstd = false;
  int lvl = 0;
  size_t frame;
  bool on = codec != nullptr && codec != Py_None;
  if (on) {
    if (!compress_options(codec, level, &zstd, &lvl)) {
      return nullptr;
    }
  } else if ((level != nullptr && level != Py_None) || (fs != nullptr && fs != Py_None)) {
    PyErr_SetString(PyExc_TypeError, "level and frame_size require compress");
    return nullptr;
  }
  if (!frame_size_option(fs, &frame)) {
    return nullptr;
  }
  PyObject *rest = PyDict_Copy(kwargs);
  if (rest == nullptr) {
    return nullptr;
  }
  for (const char *k : {"compress", "level", "frame_size"}) {
    if (PyDict_GetItemString(rest, k) != nullptr && PyDict_DelItemString(rest, k) < 0) {
      Py_DECREF(rest);
      return nullptr;
    }
  }
  size_t threads = 1;
  PyObject *t = PyDict_GetItemString(rest, "threads"); // borrowed
  if (t != nullptr) {
    Py_ssize_t n = t == Py_None ? 0 : PyNumber_AsSsize_t(t, PyExc_OverflowError);
    if (n == -1 && PyErr_Occurred()) {
      Py_DECREF(rest);
      return nullptr;
    }
    // threads=0 or None: one per processor, as in take_threads (which the
    // function called checks too).
    threads = n <= 0 ? std::max(1u, std::thread::hardware_concurrency()) : size_t(n);
  }
  PyObject *r = f(self, args, rest);
  Py_DECREF(rest);
  if (r == nullptr || !on) {
    return r;
  }
  PyObject *c = compress_buffer(PyBytes_AS_STRING(r), size_t(PyBytes_GET_SIZE(r)), zstd, lvl,
                                frame, threads);
  Py_DECREF(r);
  return c;
}

PyObject *dumpb_many_entry(PyObject *self, PyObject *args, PyObject *kwargs) {
  return with_compress(dumpb_many, self, args, kwargs);
}

PyObject *dumpb_arrow_entry(PyObject *self, PyObject *args, PyObject *kwargs) {
  return with_compress(dumpb_arrow, self, args, kwargs);
}

PyMethodDef methods[] = {
    {"_parse_only", parse_only, METH_O, "Parse without building objects."},
    {"loads", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(loads)),
     METH_FASTCALL | METH_KEYWORDS,
     "loads(data, /, *, type=None, fields=None, default=None)\n--\n\n"
     "Deserialize JSON to Python objects. With type (a dataclass, TypedDict, NamedTuple, "
     "enum, container, union, literal or scalar type), the document as an instance of the "
     "type, checked: ValidationError otherwise. With fields (a JSON Pointer, or a list or "
     "tuple of them), the value at the pointer, or a tuple of the values at the pointers "
     "(default where a pointer leads nowhere), as in loads_many."},
    {"minify", minify, METH_O,
     "minify(data, /)\n--\n\n"
     "Remove insignificant whitespace from JSON and return bytes. "
     "Does not parse or validate the document. An unterminated string raises JSONDecodeError."},
    {"dumps", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(dumps)),
     METH_VARARGS | METH_KEYWORDS,
     "Serialize obj to a JSON str. Same arguments and output as json.dumps."},
    {"dumpb", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(dumpb)),
     METH_FASTCALL | METH_KEYWORDS,
     "Serialize obj to JSON bytes, with the arguments and output of orjson.dumps."},
    {"dump", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(dump)),
     METH_VARARGS | METH_KEYWORDS,
     "Serialize obj as JSON to fp (a file with a write method), like json.dump."},
    {"load", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(load)),
     METH_FASTCALL | METH_KEYWORDS,
     "load(fp, /, *, type=None, fields=None, default=None)\n--\n\n"
     "Deserialize JSON from fp (a file with a read method), like json.load; type, fields "
     "and default as in loads."},
    {"load_file", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(load_file)),
     METH_FASTCALL | METH_KEYWORDS,
     "load_file(path, /, *, type=None, fields=None, default=None)\n--\n\n"
     "Deserialize the JSON file at path, like loads."},
    {"parse_file", parse_file, METH_O,
     "parse_file(path, /)\n--\n\nParse the JSON file at path lazily, like parse."},
    {"loads_many", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(loads_many)),
     METH_VARARGS | METH_KEYWORDS,
     "Iterate over the JSON documents of data (NDJSON, JSON Lines, ...), like loads; "
     "with threads=N, the list of the documents, built by N threads; with type=T, "
     "the documents as instances of T (see loads)."},
    {"parse_many", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(parse_many)),
     METH_VARARGS | METH_KEYWORDS,
     "Iterate over the JSON documents of data lazily, like parse."},
    {"count_many", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(count_many)),
     METH_VARARGS | METH_KEYWORDS,
     "count_many(data, *, where=None, format, batch_size, threads): the number of JSON documents of data (NDJSON, JSON Lines, ...) that satisfy where, "
     "checked without making Python objects. where is a dict of JSON pointers to "
     "conditions (all must hold), or a list of such dicts (one must hold)."},
#ifdef Py_GIL_DISABLED
    {"_stop_pool", stop_pool, METH_NOARGS, "Stop the worker threads (at exit)."},
#endif
    {"dumpb_many",
     reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(dumpb_many_entry)),
     METH_VARARGS | METH_KEYWORDS,
     "dumpb_many(records, /, default=None, option=None, *, threads=None, compress=None, "
     "level=None, frame_size=None)\n--\n\n"
     "The records as NDJSON bytes: each as dumpb writes it, then a newline.\n"
     "With threads (free-threaded Python), the records are encoded on several threads. "
     "With compress ('zstd' or 'gzip'), the output is compressed as compress() does."},
    {"compress", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(compress)),
     METH_VARARGS | METH_KEYWORDS,
     "compress(data, /, format='zstd', *, level=None, threads=None, frame_size=None)"
     "\n--\n\n"
     "data (bytes-like, or str as UTF-8) compressed as zstd frames or gzip members of about "
     "frame_size bytes each (256 KiB by default), cut after a line feed: on several threads "
     "with threads=, and read back on several threads by decompress and the streams. "
     "level: zstd from -131072 to 22 (default 3), gzip from 0 to 12 (default 6)."},
    {"loads_arrow", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(loads_arrow)),
     METH_VARARGS | METH_KEYWORDS,
     "loads_arrow(data, /, schema=None, *, block_size=1048576, error_on_unknown_fields=False, "
     "validate_skipped=True, threads=None)\n--\n\n"
     "Read NDJSON into Arrow record batches (an ArrowStream), given a schema or inferring it."},
    {"load_arrow_file",
     reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(load_arrow_file)),
     METH_VARARGS | METH_KEYWORDS,
     "load_arrow_file(path, /, schema=None, *, block_size=1048576, "
     "error_on_unknown_fields=False, validate_skipped=True, threads=None)\n--\n\n"
     "Read the NDJSON file at path into Arrow record batches, like loads_arrow."},
    {"dumpb_arrow",
     reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(dumpb_arrow_entry)),
     METH_VARARGS | METH_KEYWORDS,
     "dumpb_arrow(data, /, *, write_nulls=True, threads=None, compress=None, level=None, "
     "frame_size=None)\n--\n\n"
     "Arrow data (a pyarrow.Table, a polars.DataFrame...) as NDJSON bytes: one object per row; "
     "with compress ('zstd' or 'gzip'), those bytes compressed."},
    {"json_to_msgpack",
     reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(json_to_msgpack)),
     METH_VARARGS | METH_KEYWORDS,
     "json_to_msgpack(data, /, *, ndjson=False, block_size=1048576, threads=None)\n--\n\n"
     "JSON (bytes, bytearray, memoryview or str) as MessagePack bytes, in the most compact "
     "encoding. With ndjson, each document of the input becomes one MessagePack value."},
    {"msgpack_to_json",
     reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(msgpack_to_json)),
     METH_VARARGS | METH_KEYWORDS,
     "msgpack_to_json(data, /, *, stream=False, validate_utf8=True, binary_as_base64=True, "
     "ext_as_null=False, block_size=1048576, threads=None)\n--\n\n"
     "MessagePack (a bytes-like object) as compact JSON bytes. With stream, each of the "
     "values of the input becomes one line of NDJSON."},
    {"map_many", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(map_many)),
     METH_VARARGS | METH_KEYWORDS,
     "map_many(fn, data, *, format, batch_size, threads, lazy, fields, default, type, "
     "drop_none=False): the list of fn(doc) for the documents of data, with fn called in "
     "the threads; with drop_none, the results that are None are left out."},
    {"parse", parse, METH_O,
     "parse(data, /)\n--\n\n"
     "Parse JSON lazily: objects and arrays are returned as read-only views "
     "(Object, Array) whose values are converted on access."},
    {"decompress", reinterpret_cast<PyCFunction>(reinterpret_cast<void (*)(void)>(decompress)),
     METH_VARARGS | METH_KEYWORDS,
     "decompress(data, /, *, max_size=None, threads=None)\n--\n\n"
     "Decompress gzip or zstd data (detected from its first bytes) to bytes. zstd data made "
     "of frames that record their size is decompressed on several threads with threads=. "
     "ValueError if the data is corrupted, or if its decompressed size exceeds max_size."},
    {"_zstd_stream", zstd_stream, METH_NOARGS, "A zstd decoder for data in pieces."},
    {"_in_place", in_place_private, METH_O, "Whether a stream parses the buffer in place."},
    {"_zstd_complete", zstd_complete, METH_VARARGS, "The bytes of the whole zstd frames at the start."},
    {"_zstd_feed", zstd_feed, METH_VARARGS,
     "(decompressed bytes, whether the last frame is complete) for the next piece."},
    {"_decompressed", decompressed_private, METH_VARARGS,
     "Decompress gzip or zstd data; other data is returned as is."},
    {"release", release, METH_NOARGS,
     "Release the simdjson parser and string caches retained by this thread."},
    {nullptr, nullptr, 0, nullptr},
};

// collections.abc.<name>.register(type)
int register_abc(const char *name, PyTypeObject *type) {
  PyObject *abc = PyImport_ImportModule("collections.abc");
  PyObject *cls = abc ? PyObject_GetAttrString(abc, name) : nullptr;
  PyObject *r = cls ? PyObject_CallMethod(cls, "register", "O", type) : nullptr;
  Py_XDECREF(abc);
  Py_XDECREF(cls);
  Py_XDECREF(r);
  return r == nullptr ? -1 : 0;
}

// Multi-phase init so the module can declare that it does not need the GIL.
// Exception types are process-global, so subinterpreters stay unsupported.
int exec_fastsimdjson(PyObject *module) {
#ifdef Py_GIL_DISABLED
  {
    PyObject *atexit = PyImport_ImportModule("atexit");
    PyObject *stop = atexit ? PyObject_GetAttrString(module, "_stop_pool") : nullptr;
    PyObject *r = stop ? PyObject_CallMethod(atexit, "register", "O", stop) : nullptr;
    Py_XDECREF(r);
    Py_XDECREF(stop);
    Py_XDECREF(atexit);
    if (r == nullptr) {
      return -1;
    }
#ifndef _WIN32
    static bool atfork_done = false;
    if (!atfork_done) {
      pthread_atfork(nullptr, nullptr, pool_after_fork);
      atfork_done = true;
    }
#endif
  }
#endif
#if FSJ_AVX512
  has_avx512 = detect_avx512();
#endif
  if (json_loads == nullptr) {
    PyObject *json = PyImport_ImportModule("json");
    if (json == nullptr) {
      return -1;
    }
    json_JSONDecodeError = PyObject_GetAttrString(json, "JSONDecodeError");
    json_loads = PyObject_GetAttrString(json, "loads");
    json_dumps = PyObject_GetAttrString(json, "dumps");
    json_dump = PyObject_GetAttrString(json, "dump");
    json_JSONEncoder = PyObject_GetAttrString(json, "JSONEncoder");
    PyObject *decoder = PyObject_GetAttrString(json, "_default_decoder");
    if (decoder != nullptr) {
      json_raw_decode = PyObject_GetAttrString(decoder, "raw_decode");
      Py_DECREF(decoder);
    }
    PyObject *io = PyImport_ImportModule("io");
    if (io != nullptr) {
      io_open = PyObject_GetAttrString(io, "open");
      Py_DECREF(io);
    }
    Py_DECREF(json);
    if (json_JSONDecodeError == nullptr || json_loads == nullptr ||
        json_dumps == nullptr || json_dump == nullptr || json_JSONEncoder == nullptr ||
        json_raw_decode == nullptr || io_open == nullptr) {
      Py_CLEAR(json_JSONDecodeError);
      Py_CLEAR(json_loads);
      Py_CLEAR(json_dumps);
      Py_CLEAR(json_dump);
      Py_CLEAR(json_JSONEncoder);
      Py_CLEAR(json_raw_decode);
      Py_CLEAR(io_open);
      return -1;
    }
  }
  if (EnumType == nullptr) {
    PyObject *enum_module = PyImport_ImportModule("enum");
    EnumType = enum_module ? PyObject_GetAttrString(enum_module, "Enum") : nullptr;
    Py_XDECREF(enum_module);
    if (EnumType == nullptr) {
      return -1;
    }
  }
  if (mmap_mmap == nullptr) {
    PyObject *module = PyImport_ImportModule("mmap");
    if (module == nullptr) {
      return -1;
    }
    mmap_ACCESS_READ = PyObject_GetAttrString(module, "ACCESS_READ");
    mmap_mmap = PyObject_GetAttrString(module, "mmap");
    Py_DECREF(module);
    if (mmap_ACCESS_READ == nullptr || mmap_mmap == nullptr) {
      Py_CLEAR(mmap_ACCESS_READ);
      Py_CLEAR(mmap_mmap);
      return -1;
    }
  }
  struct {
    const char *name;
    long value;
  } options[] = {{"OPT_APPEND_NEWLINE", 1024}, {"OPT_INDENT_2", 1},
                 {"OPT_NAIVE_UTC", 2},          {"OPT_NON_STR_KEYS", 4},
                 {"OPT_OMIT_MICROSECONDS", 8},  {"OPT_PASSTHROUGH_DATACLASS", 2048},
                 {"OPT_PASSTHROUGH_DATETIME", 512}, {"OPT_PASSTHROUGH_SUBCLASS", 256},
                 {"OPT_SERIALIZE_DATACLASS", 0}, {"OPT_SERIALIZE_NUMPY", 16},
                 {"OPT_SERIALIZE_UUID", 0},     {"OPT_SORT_KEYS", 32},
                 {"OPT_STRICT_INTEGER", 64},    {"OPT_UTC_Z", 128}};
  for (auto &o : options) {
    if (PyModule_AddIntConstant(module, o.name, o.value) < 0) {
      return -1;
    }
  }
  if (JSONDecodeError == nullptr) {
    // Subclass json.JSONDecodeError (itself a ValueError) for drop-in use.
    JSONDecodeError = PyErr_NewException("fastsimdjson.JSONDecodeError",
                                         json_JSONDecodeError, nullptr);
    if (JSONDecodeError == nullptr) {
      return -1;
    }
  }
  if (PyModule_AddObjectRef(module, "JSONDecodeError", JSONDecodeError) < 0) {
    return -1;
  }
  if (ValidationError == nullptr) {
    ValidationError = PyErr_NewExceptionWithDoc(
        "fastsimdjson.ValidationError",
        "The JSON is valid but does not match the type given to loads(type=...).",
        PyExc_ValueError, nullptr);
    if (ValidationError == nullptr) {
      return -1;
    }
  }
  if (PyModule_AddObjectRef(module, "ValidationError", ValidationError) < 0) {
    return -1;
  }
  struct {
    PyTypeObject **type;
    PyType_Spec *spec;
  } types[] = {{&DocumentType, &document_spec}, {&ObjectType, &object_spec},
               {&ArrayType, &array_spec},       {&IterType, &iter_spec},
               {&StreamType, &stream_spec},     {&ArrowStreamType, &arrow_stream_spec}};
  for (auto &t : types) {
    if (*t.type == nullptr) {
      *t.type = reinterpret_cast<PyTypeObject *>(PyType_FromSpec(t.spec));
      if (*t.type == nullptr) {
        return -1;
      }
#if defined(Py_GIL_DISABLED) && PY_VERSION_HEX >= 0x030E0000
      // Each instance holds a reference to its heap type, released in its
      // dealloc with Py_DECREF. CPython takes that reference with a
      // per-thread count, but without the GIL, Py_DECREF is an atomic
      // operation on the type, which all the threads making views contend
      // for (views from 64 threads ran about 100 times slower than from
      // one). Immortal types are not counted. The types are kept for the
      // life of the process anyway (no subinterpreters).
      _Py_SetImmortal(reinterpret_cast<PyObject *>(*t.type));
#endif
    }
  }
  // fetch and load_url: a few lines of Python over urllib.request, which is
  // imported on the first call, not with the module.
  static const char url_source[] = R"PY(
def _first_keys(pairs):
    """An object of json with the first value of a repeated key, as fields=
    and where= read them (simdjson and at_pointer do too)."""
    d = {}
    for k, v in pairs:
        d.setdefault(k, v)
    return d

def _first_keys_decoder():
    import json
    return json.JSONDecoder(object_pairs_hook=_first_keys)

_first_keys_decoder = _first_keys_decoder()

def _first_keys_loads(s):
    """json.loads(s), with the first value of a repeated key."""
    import json
    return json.loads(s, object_pairs_hook=_first_keys)

def open_url(url, *, headers=None, timeout=None):
    """open_url(url, *, headers=None, timeout=None)

Open url (a str or a urllib.request.Request) with urllib.request, asking
for zstd or gzip (Accept-Encoding: zstd, gzip), and return the response, a
binary file: loads_many, map_many and count_many read it as it arrives, a
window at a time, and decompress it on the way. headers are added to the
request and may replace Accept-Encoding. ValueError if the server uses
another Content-Encoding."""
    import urllib.request
    if isinstance(url, urllib.request.Request):
        request = url
    else:
        request = urllib.request.Request(url)
    if not request.has_header("Accept-encoding"):
        request.add_header("Accept-Encoding", "zstd, gzip")
    for key, value in (headers or {}).items():
        request.add_header(key, value)
    args = {} if timeout is None else {"timeout": timeout}
    response = urllib.request.urlopen(request, **args)
    encoding = (response.headers.get("Content-Encoding") or "identity").strip().lower()
    if encoding not in ("identity", "gzip", "x-gzip", "zstd"):
        response.close()
        raise ValueError(f"unsupported Content-Encoding: {encoding}")
    return response

def fetch(url, *, headers=None, timeout=None, max_size=None):
    """fetch(url, *, headers=None, timeout=None, max_size=None)

Download url (a str or a urllib.request.Request) with urllib.request, asking
for zstd or gzip (Accept-Encoding: zstd, gzip), and return the body as sent:
every function of this module reads the compressed bytes. headers are added
to the request and may replace Accept-Encoding. ValueError if the server
uses another Content-Encoding, or if the body exceeds max_size bytes."""
    if max_size is not None and max_size < 0:
        raise ValueError("max_size must be at least 0")
    with open_url(url, headers=headers, timeout=timeout) as response:
        if max_size is None:
            return response.read()
        data = response.read(max_size + 1)
        if len(data) > max_size:
            raise ValueError(f"the response exceeds max_size ({max_size} bytes)")
        return data

_UNSET = object()

def load_url(url, *, headers=None, timeout=None, max_size=None, threads=None,
             type=None, fields=None, default=_UNSET):
    """load_url(url, *, headers=None, timeout=None, max_size=None, threads=None, type=None, fields=None, default=None)

Download url with fetch(), decompress the body if it is gzip or zstd (zstd
frames on up to threads threads) and parse it like loads(), with type,
fields and default as in loads(). max_size bounds both the bytes
downloaded and the decompressed bytes."""
    options = {}
    if type is not None:
        options["type"] = type
    if fields is not None:
        options["fields"] = fields
    if default is not _UNSET:
        options["default"] = default
    if fields is not None or default is not _UNSET:
        loads(b"null", **options)  # a bad option is an error before the download
    data = fetch(url, headers=headers, timeout=timeout, max_size=max_size)
    data = _decompressed(data, -1 if max_size is None else max_size, threads or 1)
    return loads(data, **options)

# --- Sources: binary files, responses and paths --------------------------------
# loads_many, map_many and count_many call _many_source for anything but a
# str or a bytes-like object. A regular file that the threads can read as it
# is (uncompressed, or zstd frames on free-threaded Python with threads=) is
# mapped into memory and read in place. Other input is read a piece at a
# time and decompressed as it comes (gzip, zstd), into windows of about
# _WINDOW bytes cut after a line feed. Each window is parsed with
# _partial=True: a last document that the window cuts short (a document
# over several lines) is left for the next window, which starts with it.

_WINDOW = 64 << 20
_READ = 4 << 20  # bytes per read

def _codec(head):
    if head[:2] == b"\x1f\x8b":
        return "gzip"
    if len(head) >= 4:
        magic = int.from_bytes(head[:4], "little")
        if magic == 0xFD2FB528 or (magic & 0xFFFFFFF0) == 0x184D2A50:
            return "zstd"
    return None

def _mapped(src):
    """A memoryview of src mapped into memory, or None."""
    import os
    import stat
    try:
        import mmap
        fd = src.fileno()
        if src.tell() != 0:
            return None  # read from where the file is
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode) or info.st_size == 0:
            return None
        m = mmap.mmap(fd, 0, access=mmap.ACCESS_READ)
    except (AttributeError, ImportError, OSError, ValueError):
        return None
    # Only uncompressed input, and only when the stream can read the mapping
    # in place: it would copy (or decompress) the whole file otherwise.
    view = memoryview(m)
    if _codec(m[:4]) is None and _in_place(view):
        return view
    view.release()
    m.close()
    return None

def _first(src):
    """The first bytes of src (at least 4, unless it is shorter)."""
    first = src.read(_READ)
    if isinstance(first, str):
        raise TypeError("a file opened in binary mode is required, not a text file")
    if first is None:
        raise TypeError("a blocking file is required")
    while 0 < len(first) < 4:
        more = src.read(_READ)
        if not more:
            break
        first += more
    return first

_ZREAD = 4 << 20  # compressed bytes per read, for frames decompressed together
_ZSTREAM = 256 << 10  # compressed bytes per read, streaming

def _pieces(src, first, codec, threads):
    """The bytes of src after first, decompressed (codec), in pieces. zstd
    with threads: the whole frames of each read decompressed together, on
    threads threads, until a frame is too large for that (a file of one
    frame); then a frame at a time, as gzip."""
    read = src.read
    if codec == "zstd":
        pending = bytearray(first)
        eof = False
        if threads > 1:
            while True:
                # Whole frames that decompress to at most a window together.
                n, stream = _zstd_complete(pending, _WINDOW)
                if n:
                    with memoryview(pending) as m, m[:n] as frames:
                        # 8 threads decompress faster than the windows are read
                        # and copied; more cost memory (a context, an arena each).
                        out = decompress(frames, threads=min(threads, 8))
                    del pending[:n]
                    if out:
                        yield out
                    continue
                if stream or eof or len(pending) > 4 * _ZREAD:
                    break  # the end, or a frame too large or of unknown size
                more = read(_ZREAD)
                if more:
                    pending += more
                else:
                    eof = True
        decoder = _zstd_stream()
        done = True
        chunk = bytes(pending)
        del pending
        while chunk:
            at = 0
            while True:  # at most _READ bytes out per call
                with memoryview(chunk) as m, m[at:] as rest:
                    out, used, finished = _zstd_feed(decoder, rest, _READ)
                if used or out:  # an empty call between frames says nothing
                    done = finished
                at += used
                if out:
                    yield out
                if at >= len(chunk) and len(out) < _READ:
                    break
            chunk = b"" if eof else read(_ZSTREAM)
        if not done:
            raise ValueError("truncated zstd data")
        return
    import zlib
    decoder = zlib.decompressobj(31)
    fed = False
    chunk = first
    while chunk:
        while chunk:
            try:
                out = decoder.decompress(chunk, _READ)  # at most _READ bytes
            except zlib.error as e:
                raise ValueError(f"invalid gzip data: {e}") from None
            fed = True
            if out:
                yield out
            if decoder.eof:  # the next member
                chunk = decoder.unused_data
                decoder = zlib.decompressobj(31)
                fed = False
            else:
                chunk = decoder.unconsumed_tail
        chunk = read(_ZSTREAM)
    if fed and not decoder.eof:
        raise ValueError("truncated gzip data")

_PAD = 64  # SIMDJSON_PADDING: readable bytes after a window parsed in place

def _window_results(call, src, threads=1):
    """call(window, partial) for the windows of src: the results. The windows
    are views of one buffer, filled by readinto (input as it is) or with the
    decompressed pieces, and parsed in place (_inplace=True)."""
    first = _first(src)
    codec = _codec(first)
    buf = bytearray(min(_WINDOW, 1 << 20) + _PAD)  # grows to a window and a read
    size = 0

    def room(n):  # len(buf) >= size + n + _PAD
        nonlocal buf
        if size + n + _PAD > len(buf):
            # Up to a window, doubling; past it, an eighth more than needed,
            # so that a window and a piece fit without twice the memory.
            need = size + n + _PAD
            bigger = bytearray(max(min(2 * len(buf), _WINDOW + _PAD), need + need // 8))
            with memoryview(buf) as m:
                bigger[:size] = m[:size]
            buf = bigger

    def fill():
        nonlocal size
        if codec is None:
            room(len(first))
            buf[:len(first)] = first
            size = len(first)
            yield
            readinto = getattr(src, "readinto", None)
            while True:
                if readinto is None:
                    piece = src.read(_READ)
                    if not piece:
                        return
                    room(len(piece))
                    buf[size:size + len(piece)] = piece
                    size += len(piece)
                else:
                    room(_READ)
                    with memoryview(buf) as m:
                        n = readinto(m[size:size + _READ])
                    if not n:
                        return
                    size += n
                yield
        else:
            for piece in _pieces(src, first, codec, threads):
                room(len(piece))
                buf[size:size + len(piece)] = piece
                size += len(piece)
                yield

    for _ in fill():
        if size < _WINDOW:
            continue
        cut = buf.rfind(b"\n", 0, size) + 1
        if cut == 0:
            continue  # one long line so far: read on
        with memoryview(buf) as m, m[:cut] as window:
            result, used = call(window, True)
        yield result
        rest = size - used
        if rest:
            with memoryview(buf) as m:
                m[:rest] = bytes(m[used:size])
        size = rest
    with memoryview(buf) as m, m[:size] as window:
        result, used = call(window, False)
    yield result

def _lazy_documents(src, close, kwargs):
    try:
        for result in _window_results(lambda w, p: loads_many(w, _partial=p, _inplace=True, **kwargs), src):
            yield from result
    finally:
        if close is not None:
            close.close()

def _many_source(kind, fn, src, kwargs):
    import os
    kwargs.pop("_partial", None)
    kwargs.pop("_inplace", None)
    if kwargs.get("format", "whitespace") not in ("whitespace", "lines"):
        raise ValueError("a file is read with the format 'whitespace' or 'lines'")
    close = None
    if isinstance(src, os.PathLike):
        src = close = open(src, "rb")
    elif not hasattr(src, "read"):
        raise TypeError("data must be str, a bytes-like object, a binary file or a path, "
                        f"not {type(src).__name__}")
    elif isinstance(src.read(0), str):  # before the file is mapped
        raise TypeError("a file opened in binary mode is required, not a text file")
    has_threads = "threads" in kwargs
    t = kwargs.get("threads")
    threads = (os.cpu_count() or 1) if has_threads and (t is None or t == 0) else (t or 1)
    try:
        mapped = _mapped(src)
        if mapped is not None:
            if kind == "loads_many":
                return loads_many(mapped, **kwargs)
            if kind == "map_many":
                return map_many(fn, mapped, **kwargs)
            return count_many(mapped, **kwargs)
        if kind == "loads_many" and not has_threads:
            gen = _lazy_documents(src, close, kwargs)
            close = None  # the generator closes it
            return gen
        if kind == "count_many":
            return sum(_window_results(
                lambda w, p: count_many(w, _partial=p, _inplace=True, **kwargs), src, threads))
        out = []
        call = ((lambda w, p: map_many(fn, w, _partial=p, _inplace=True, **kwargs))
                if kind == "map_many"
                else (lambda w, p: loads_many(w, _partial=p, _inplace=True, **kwargs)))
        for result in _window_results(call, src, threads):
            out += result
        return out
    finally:
        if close is not None:
            close.close()
)PY";
  {
    PyObject *globals = PyModule_GetDict(module); // borrowed
    PyObject *r = PyRun_String(url_source, Py_file_input, globals, globals);
    if (r == nullptr) {
      return -1;
    }
    Py_DECREF(r);
    g_many_source = PyDict_GetItemString(globals, "_many_source"); // borrowed
    if (g_many_source == nullptr) {
      PyErr_SetString(PyExc_RuntimeError, "_many_source missing");
      return -1;
    }
    Py_INCREF(g_many_source); // kept: the module is never unloaded
    PyObject *decoder = PyDict_GetItemString(globals, "_first_keys_decoder"); // borrowed
    json_first_raw_decode =
        decoder != nullptr ? PyObject_GetAttrString(decoder, "raw_decode") : nullptr;
    if (json_first_raw_decode == nullptr) {
      return -1;
    }
    json_first_loads = PyDict_GetItemString(globals, "_first_keys_loads"); // borrowed
    if (json_first_loads == nullptr) {
      PyErr_SetString(PyExc_RuntimeError, "_first_keys_loads missing");
      return -1;
    }
    Py_INCREF(json_first_loads); // kept: the module is never unloaded
  }
  // isinstance(x, Mapping) / isinstance(x, Sequence) hold for the views.
  if (register_abc("Mapping", ObjectType) < 0 || register_abc("Sequence", ArrayType) < 0 ||
      PyModule_AddObjectRef(module, "Object", reinterpret_cast<PyObject *>(ObjectType)) < 0 ||
      PyModule_AddObjectRef(module, "Array", reinterpret_cast<PyObject *>(ArrayType)) < 0 ||
      PyModule_AddObjectRef(module, "ArrowStream",
                            reinterpret_cast<PyObject *>(ArrowStreamType)) < 0) {
    return -1;
  }
  return 0;
}

PyModuleDef_Slot module_slots[] = {
    {Py_mod_exec, reinterpret_cast<void *>(exec_fastsimdjson)},
#if PY_VERSION_HEX >= 0x030C0000
    {Py_mod_multiple_interpreters, Py_MOD_MULTIPLE_INTERPRETERS_NOT_SUPPORTED},
#endif
#if PY_VERSION_HEX >= 0x030D0000
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
#endif
    {0, nullptr},
};

PyModuleDef module_def = {
    PyModuleDef_HEAD_INIT, "fastsimdjson", "Fast JSON parsing with simdjson.",
    0, methods, module_slots,
};

} // namespace

PyMODINIT_FUNC PyInit_fastsimdjson(void) {
#ifdef _WIN32
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  long ps = long(si.dwPageSize);
#else
  long ps = sysconf(_SC_PAGESIZE);
#endif
  if (ps > 0) {
    g_page_size = size_t(ps);
  }
  return PyModuleDef_Init(&module_def);
}
