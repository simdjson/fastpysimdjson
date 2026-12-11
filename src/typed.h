// Typed decoding: loads(data, type=T) builds instances of T (dataclasses,
// TypedDicts, NamedTuples, enums, containers, unions, literals and scalars)
// straight from the simdjson tape, checking the types on the way.
//
// A type is described once, in Python (typing and dataclasses do the work),
// as a list of nodes; the nodes are compiled into a TypePlan cached per type.
// The same decoder runs on the tape and, for the documents that only json
// accepts (NaN, numbers out of range), on the Python objects json made.
//
// Included in the anonymous namespace of fastsimdjson.cpp.

PyObject *ValidationError = nullptr;
PyObject *typed_describe = nullptr; // the Python function below
PyObject *typed_cache = nullptr;    // type -> capsule holding its TypePlan
constexpr Py_ssize_t TYPED_CACHE_MAX = 1024;
PyObject *typed_post_init = nullptr;
PyObject *typed_empty_tuple = nullptr;

const char typed_describe_source[] = R"PY(
import collections.abc as abc
import dataclasses
import enum
import sys
import typing
import types

NULL, BOOL, INT, FLOAT, STR, ARRAY, OBJECT = (1 << k for k in range(7))
ANY = 127
UNIONS = (typing.Union, getattr(types, "UnionType", typing.Union))
LISTS = (list, abc.Sequence, abc.MutableSequence, abc.Collection, abc.Iterable)
SETS = (set, abc.Set, abc.MutableSet)
DICTS = (dict, abc.Mapping, abc.MutableMapping)
WRAPPER_NAMES = ("Annotated", "Required", "NotRequired", "ReadOnly", "Final")
KIND_NAMES = ("null", "bool", "int", "float", "str", "array", "object")


def wrappers():
    # typing's, and typing_extensions' when a type uses it (then it is
    # imported): on older Pythons, its NotRequired and ReadOnly are its own.
    w = {getattr(typing, n) for n in WRAPPER_NAMES if hasattr(typing, n)}
    te = sys.modules.get("typing_extensions")
    if te is not None:
        w.update(getattr(te, n) for n in WRAPPER_NAMES if hasattr(te, n))
    return w


def is_typeddict(t):
    # typing.is_typeddict is false for a typing_extensions.TypedDict: both
    # make dict subclasses with __required_keys__.
    return (isinstance(t, type) and issubclass(t, dict) and
            hasattr(t, "__required_keys__") and hasattr(t, "__optional_keys__"))


def strip(t):
    w = wrappers()
    aliases = []
    while True:
        if typing.get_origin(t) in w:
            t = typing.get_args(t)[0]
        elif hasattr(t, "__supertype__"):  # NewType
            t = t.__supertype__
        elif type(t).__name__ == "TypeAliasType":  # type X = ...
            if any(a is t for a in aliases):
                raise TypeError(f"Type alias {t!r} refers only to itself")
            aliases.append(t)
            t = t.__value__
        else:
            return t


def value_mask(v):
    if v is None:
        return NULL
    if isinstance(v, bool):
        return BOOL
    if isinstance(v, int):
        return INT
    if isinstance(v, str):
        return STR
    raise TypeError(f"Literal and Enum values must be str, int, bool or None, not {v!r}")


def base_of(t):
    return typing.get_origin(t) or t


def mask(t, seen=()):
    t = strip(t)
    if any(u is t or u == t for u in seen):
        raise TypeError(f"Type {t!r} has a union that contains itself")
    if t is typing.Any or t is object:
        return ANY
    if t is None or t is type(None):
        return NULL
    if t is bool:
        return BOOL
    if t is int:
        return INT
    if t is float:
        return INT | FLOAT
    if t is str:
        return STR
    origin = typing.get_origin(t)
    if origin in UNIONS:
        m = 0
        for a in typing.get_args(t):
            m |= mask(a, seen + (t,))
        return m
    if is_literal(origin):
        m = 0
        for v in typing.get_args(t):
            m |= value_mask(v)
        return m
    base = base_of(t)
    if base in LISTS or base in SETS or base is frozenset or base is tuple:
        return ARRAY
    if base in DICTS:
        return OBJECT
    if isinstance(t, type):
        if issubclass(t, enum.Enum):
            m = 0
            for member in t:
                m |= value_mask(member.value)
            return m
        if dataclasses.is_dataclass(t) or is_typeddict(t):
            return OBJECT
        if issubclass(t, tuple) and hasattr(t, "_fields"):
            return ARRAY
    return 0


def is_any(t):
    return t is typing.Any or t is object


def is_literal(origin):
    te = sys.modules.get("typing_extensions")
    return origin is typing.Literal or (te is not None and origin is getattr(te, "Literal", None))


def unhashable(t, seen=None):
    """True when the values decoded for t can never be set elements."""
    t = strip(t)
    seen = set() if seen is None else seen
    if id(t) in seen:
        return False
    seen.add(id(t))
    origin, args = typing.get_origin(t), typing.get_args(t)
    if origin in UNIONS:
        return any(unhashable(a, seen) for a in args)
    base = base_of(t)
    if base in LISTS or base in SETS or base in DICTS or is_typeddict(t):
        return True
    if base is tuple or base is frozenset:
        return any(unhashable(a, seen) for a in args if a is not Ellipsis and a != ())
    return isinstance(t, type) and getattr(t, "__hash__", None) is None


def set_node(name, t, m, args, visit):
    item = args[0] if args else typing.Any
    if unhashable(item):
        raise TypeError(f"Set elements must be hashable - {t!r} is not supported")
    return (name, m, visit(item))


def display_mask(t):
    """The kinds named in error messages: those of mask(t), but an int that
    only a float accepts is not named."""
    t = strip(t)
    if t is float:
        return FLOAT
    if typing.get_origin(t) in UNIONS:
        m = 0
        for a in typing.get_args(t):
            m |= display_mask(a)
        return m
    return mask(t)


def describe(root):
    nodes = []
    memo = {}

    def visit(t):
        try:
            return memo[t]
        except (KeyError, TypeError):
            pass
        i = len(nodes)
        nodes.append(None)
        try:
            memo[t] = i
        except TypeError:
            pass
        nodes[i] = node(t)
        return i

    def node(t):
        if isinstance(t, (str, typing.ForwardRef)):
            raise TypeError(f"Unresolved forward reference {t!r}")
        t = strip(t)
        m = mask(t) | display_mask(t) << 8
        if is_any(t) or (typing.get_origin(t) in UNIONS and
                         any(is_any(strip(a)) for a in typing.get_args(t))):
            return ("any", m)
        for scalar, name in ((None, "none"), (type(None), "none"), (bool, "bool"),
                             (int, "int"), (float, "float"), (str, "str")):
            if t is scalar:
                return (name, m)
        origin, args = typing.get_origin(t), typing.get_args(t)
        if origin in UNIONS:
            members = [a for a in args if strip(a) not in (None, type(None))]
            if len(members) == 1:
                return ("optional", m, visit(members[0]))
            table = [-1] * 7
            float_owner = [False] * 7
            for a in args:
                i = visit(a)
                am = mask(a)
                is_float = strip(a) is float
                for k in range(7):
                    if not am >> k & 1:
                        continue
                    if table[k] != -1:
                        # An integer goes to int rather than to float.
                        if k == 2 and is_float:
                            continue
                        if not (k == 2 and float_owner[k]):
                            raise TypeError(f"Type unions may not contain more than one "
                                            f"{KIND_NAMES[k]} type - {t!r} is not supported")
                    table[k] = i
                    float_owner[k] = is_float
            return ("union", m, tuple(table))
        if is_literal(origin):
            # Two sets: 1 == True and 0 == False, but JSON 1 is not true.
            return ("literal", m, frozenset(a for a in args if not isinstance(a, bool)),
                    frozenset(a for a in args if isinstance(a, bool)))
        base = base_of(t)
        if base in LISTS:
            return ("list", m, visit(args[0] if args else typing.Any))
        if base in SETS:
            return set_node("set", t, m, args, visit)
        if base is frozenset:
            return set_node("frozenset", t, m, args, visit)
        if base is tuple:
            if t is tuple or t is typing.Tuple:
                return ("vartuple", m, visit(typing.Any))
            if len(args) == 2 and args[1] is Ellipsis:
                return ("vartuple", m, visit(args[0]))
            if not args or args == ((),):  # tuple[()]: no args from Python 3.11 on
                return ("tuple", m, ())
            return ("tuple", m, tuple(visit(a) for a in args))
        if base in DICTS:
            key = strip(args[0]) if args else str
            if key not in (str, typing.Any, object):
                raise TypeError(f"Only str keys are supported in dicts - {t!r} is not supported")
            return ("dict", m, visit(args[1] if args else typing.Any))
        if isinstance(t, type) and m:
            if issubclass(t, enum.Enum):
                return ("enum", m, t, {member.value: member for member in t})
            if dataclasses.is_dataclass(t):
                hints = typing.get_type_hints(t)
                for name, h in hints.items():
                    if isinstance(h, dataclasses.InitVar):
                        raise TypeError(f"InitVar fields are not supported - {t!r}")
                fields = []
                for f in dataclasses.fields(t):
                    if f.default is not dataclasses.MISSING:
                        kind, default = 1, f.default
                    elif f.default_factory is not dataclasses.MISSING:
                        kind, default = 2, f.default_factory
                    else:
                        kind, default = 0, None
                    child = visit(hints[f.name]) if f.init else -1
                    descr = None
                    for base in t.__mro__:
                        if f.name in base.__dict__:
                            descr = base.__dict__[f.name]
                            break
                    fields.append((f.name, child, kind, default, descr))
                return ("dataclass", m, t, tuple(fields), hasattr(t, "__post_init__"))
            if is_typeddict(t):
                hints = typing.get_type_hints(t)
                required = t.__required_keys__
                return ("typeddict", m, t,
                        tuple((k, visit(v), 0 if k in required else 3, None)
                              for k, v in hints.items()))
            if issubclass(t, tuple) and hasattr(t, "_fields"):
                hints = typing.get_type_hints(t) if getattr(t, "__annotations__", None) else {}
                defaults = tuple(t._field_defaults[f] for f in t._fields
                                 if f in t._field_defaults)
                return ("namedtuple", m, t,
                        tuple(visit(hints.get(f, typing.Any)) for f in t._fields), defaults)
        raise TypeError(f"Type {t!r} is not supported")

    root_index = visit(root)
    return root_index, tuple(nodes)
)PY";

enum class TKind : uint8_t {
  Any, None, Bool, Int, Float, Str, Optional, Union, Literal, Enum,
  List, Set, FrozenSet, VarTuple, Tuple, Dict, Dataclass, TypedDict, NamedTuple
};

const char *const json_kind_names[7] = {"null", "bool", "int", "float", "str", "array", "object"};

struct TField {
  PyObject *name = nullptr; // borrowed from the description
  const char *key = nullptr;
  size_t key_len = SIZE_MAX; // SIZE_MAX: not read from JSON (init=False)
  Py_hash_t hash = 0;
  Py_ssize_t slot_offset = -1; // >= 0 for __slots__ T_OBJECT_EX member_descriptor
  int32_t node = -1;
  uint8_t dflt_kind = 0; // 0 required, 1 default, 2 default factory, 3 optional key
  PyObject *dflt = nullptr; // borrowed
};

struct TFieldSlot {
  uint32_t hash = 0;
  int32_t field = -1; // -1 means empty
};

struct TStrLut {
  const char *s;
  size_t len;
  uint32_t hash;
  PyObject *result; // borrowed from desc
};

struct TIntLut {
  int64_t val;
  PyObject *result; // borrowed from desc
};

struct TNode {
  TKind kind = TKind::Any;
  uint8_t mask = 127; // JSON kinds accepted (bit k: json_kind_names[k])
  uint8_t shown = 127; // the kinds that error messages name
  int32_t child = -1;
  int32_t dispatch[7] = {-1, -1, -1, -1, -1, -1, -1};
  std::vector<int32_t> items;
  std::vector<TField> fields;
  uint64_t field_len_mask = 0; // bit k set iff some JSON field has length k (< 64)
  bool has_long_field = false; // some JSON field has length >= 64
  std::vector<TFieldSlot> field_table;
  size_t field_table_mask = 0;
  std::vector<TStrLut> str_lut;
  uint64_t str_lut_len_mask = 0;
  bool str_lut_has_long = false;
  std::vector<int32_t> str_lut_table; // -1 means empty, else index into str_lut
  size_t str_lut_mask = 0;
  std::vector<TIntLut> int_lut;
  std::vector<int32_t> int_lut_table; // -1 means empty, else index into int_lut
  size_t int_lut_mask = 0;
  PyObject *bool_lut[2] = {nullptr, nullptr};
  PyObject *none_lut = nullptr;
  PyObject *cls = nullptr;      // borrowed
  PyObject *values = nullptr;   // borrowed: literal values (not bools), enum value -> member
  PyObject *bools = nullptr;    // borrowed: literal values that are bools
  PyObject *defaults = nullptr; // borrowed: NamedTuple defaults
  bool post_init = false;
  bool use_tp_alloc = false; // true when dataclass uses object.__new__
};

struct TypePlan {
  std::vector<TNode> nodes;
  int32_t root = 0;
  PyObject *desc = nullptr; // keeps the borrowed objects alive
  ~TypePlan() { Py_XDECREF(desc); }
};

void typed_plan_free(PyObject *capsule) {
  delete static_cast<TypePlan *>(PyCapsule_GetPointer(capsule, nullptr));
}

std::atomic<bool> typed_ready{false};
std::mutex typed_init_mutex;

// Runs the Python helper on first use (it imports typing, dataclasses and
// enum, which a plain loads does not need). Threads that get there together
// all run it; the first to finish publishes its objects.
bool typed_init() {
  if (typed_ready.load(std::memory_order_acquire)) {
    return true;
  }
  PyObject *globals = PyDict_New();
  PyObject *builtins = PyImport_ImportModule("builtins");
  if (globals == nullptr || builtins == nullptr ||
      PyDict_SetItemString(globals, "__builtins__", builtins) < 0) {
    Py_XDECREF(globals);
    Py_XDECREF(builtins);
    return false;
  }
  Py_DECREF(builtins);
  PyObject *r = PyRun_String(typed_describe_source, Py_file_input, globals, globals);
  if (r == nullptr) {
    Py_DECREF(globals);
    return false;
  }
  Py_DECREF(r);
  PyObject *fn = Py_XNewRef(PyDict_GetItemString(globals, "describe"));
  Py_DECREF(globals);
  PyObject *cache = PyDict_New();
  PyObject *post_init = PyUnicode_InternFromString("__post_init__");
  PyObject *empty = PyTuple_New(0);
  if (fn == nullptr || cache == nullptr || post_init == nullptr || empty == nullptr) {
    Py_XDECREF(fn);
    Py_XDECREF(cache);
    Py_XDECREF(post_init);
    Py_XDECREF(empty);
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(typed_init_mutex);
    if (!typed_ready.load(std::memory_order_relaxed)) {
      typed_describe = fn;
      typed_cache = cache;
      typed_post_init = post_init;
      typed_empty_tuple = empty;
      typed_ready.store(true, std::memory_order_release);
      return true;
    }
  }
  Py_DECREF(fn);
  Py_DECREF(cache);
  Py_DECREF(post_init);
  Py_DECREF(empty);
  return true;
}

bool compile_fields(TNode &n, PyObject *fields, bool is_dataclass) {
  Py_ssize_t nf = PyTuple_GET_SIZE(fields);
  n.fields.resize(size_t(nf));
  size_t json_fields = 0;
#if PY_VERSION_HEX >= 0x030C0000
  constexpr int kObjEx = Py_T_OBJECT_EX;
  constexpr int kReadOnly = Py_READONLY;
#else
  constexpr int kObjEx = T_OBJECT_EX;
  constexpr int kReadOnly = READONLY;
#endif
  for (Py_ssize_t f = 0; f < nf; f++) {
    PyObject *t = PyTuple_GET_ITEM(fields, f);
    TField &tf = n.fields[size_t(f)];
    tf.name = PyTuple_GET_ITEM(t, 0);
    tf.node = int32_t(PyLong_AsLong(PyTuple_GET_ITEM(t, 1)));
    tf.dflt_kind = uint8_t(PyLong_AsLong(PyTuple_GET_ITEM(t, 2)));
    tf.dflt = PyTuple_GET_ITEM(t, 3);
    tf.hash = PyObject_Hash(tf.name);
    if (tf.hash == -1) {
      return false;
    }
    if (is_dataclass && PyTuple_GET_SIZE(t) >= 5) {
      PyObject *descr = PyTuple_GET_ITEM(t, 4);
      if (descr != Py_None && Py_IS_TYPE(descr, &PyMemberDescr_Type)) {
        PyMemberDef *md = reinterpret_cast<PyMemberDescrObject *>(descr)->d_member;
        if (md != nullptr && md->type == kObjEx && !(md->flags & kReadOnly)) {
          tf.slot_offset = md->offset;
        }
      }
    }
    if (tf.node >= 0) {
      Py_ssize_t len;
      tf.key = PyUnicode_AsUTF8AndSize(tf.name, &len);
      if (tf.key == nullptr) {
        return false;
      }
      tf.key_len = size_t(len);
      if (tf.key_len < 64) {
        n.field_len_mask |= (uint64_t(1) << tf.key_len);
      } else {
        n.has_long_field = true;
      }
      json_fields++;
    }
  }
  if (json_fields >= 4) {
    size_t cap = 16;
    while (cap < json_fields * 2) {
      cap <<= 1;
    }
    n.field_table.assign(cap, TFieldSlot{});
    n.field_table_mask = cap - 1;
    for (size_t f = 0; f < size_t(nf); f++) {
      const TField &tf = n.fields[f];
      if (tf.node < 0) {
        continue;
      }
      uint32_t h = hash_bytes32(tf.key, tf.key_len);
      for (size_t pos = h & n.field_table_mask;; pos = (pos + 1) & n.field_table_mask) {
        if (n.field_table[pos].field < 0) {
          n.field_table[pos] = {h, int32_t(f)};
          break;
        }
      }
    }
  }
  return true;
}

void compile_lut_entry(TNode &n, PyObject *key, PyObject *result, bool allow_bool) {
  if (key == Py_None) {
    n.none_lut = result;
  } else if (PyBool_Check(key)) {
    if (allow_bool) {
      n.bool_lut[key == Py_True ? 1 : 0] = result;
    }
  } else if (PyUnicode_Check(key)) {
    Py_ssize_t len;
    const char *s = PyUnicode_AsUTF8AndSize(key, &len);
    if (s != nullptr) {
      n.str_lut.push_back({s, size_t(len), hash_bytes32(s, size_t(len)), result});
    } else {
      PyErr_Clear();
    }
  } else if (PyLong_Check(key)) {
    int overflow = 0;
    long long iv = PyLong_AsLongLongAndOverflow(key, &overflow);
    if (overflow == 0 && !(iv == -1 && PyErr_Occurred())) {
      n.int_lut.push_back({int64_t(iv), result});
    } else {
      PyErr_Clear();
    }
  }
}

inline uint32_t hash_i64(int64_t v) {
  uint64_t x = uint64_t(v);
  x ^= x >> 33;
  x *= 0xFF51AFD7ED558CCDULL;
  x ^= x >> 33;
  return uint32_t(x);
}

void finalize_luts(TNode &n) {
  size_t ns = n.str_lut.size();
  for (size_t i = 0; i < ns; i++) {
    size_t len = n.str_lut[i].len;
    if (len < 64) {
      n.str_lut_len_mask |= (uint64_t(1) << len);
    } else {
      n.str_lut_has_long = true;
    }
  }
  if (ns >= 6) {
    size_t cap = 16;
    while (cap < ns * 2) {
      cap <<= 1;
    }
    n.str_lut_table.assign(cap, -1);
    n.str_lut_mask = cap - 1;
    for (size_t i = 0; i < ns; i++) {
      uint32_t h = n.str_lut[i].hash;
      for (size_t pos = h & n.str_lut_mask;; pos = (pos + 1) & n.str_lut_mask) {
        if (n.str_lut_table[pos] < 0) {
          n.str_lut_table[pos] = int32_t(i);
          break;
        }
      }
    }
  }
  size_t ni = n.int_lut.size();
  if (ni >= 6) {
    size_t cap = 16;
    while (cap < ni * 2) {
      cap <<= 1;
    }
    n.int_lut_table.assign(cap, -1);
    n.int_lut_mask = cap - 1;
    for (size_t i = 0; i < ni; i++) {
      uint32_t h = hash_i64(n.int_lut[i].val);
      for (size_t pos = h & n.int_lut_mask;; pos = (pos + 1) & n.int_lut_mask) {
        if (n.int_lut_table[pos] < 0) {
          n.int_lut_table[pos] = int32_t(i);
          break;
        }
      }
    }
  }
}

inline PyObject *lookup_str_lut(const TNode &n, const char *s, size_t len) {
  if (!n.str_lut_has_long && (len >= 64 || !(n.str_lut_len_mask & (uint64_t(1) << len)))) {
    return nullptr;
  }
  if (!n.str_lut_table.empty()) {
    uint32_t h = hash_bytes32(s, len);
    const int32_t *tab = n.str_lut_table.data();
    const TStrLut *luts = n.str_lut.data();
    size_t mask = n.str_lut_mask;
    for (size_t pos = h & mask;; pos = (pos + 1) & mask) {
      int32_t idx = tab[pos];
      if (idx < 0) {
        return nullptr;
      }
      const TStrLut &e = luts[size_t(idx)];
      if (e.hash == h && e.len == len && memcmp(e.s, s, len) == 0) {
        return e.result;
      }
    }
  }
  for (const TStrLut &e : n.str_lut) {
    if (e.len == len && memcmp(e.s, s, len) == 0) {
      return e.result;
    }
  }
  return nullptr;
}

inline PyObject *lookup_int_lut(const TNode &n, int64_t iv) {
  if (!n.int_lut_table.empty()) {
    uint32_t h = hash_i64(iv);
    const int32_t *tab = n.int_lut_table.data();
    const TIntLut *luts = n.int_lut.data();
    size_t mask = n.int_lut_mask;
    for (size_t pos = h & mask;; pos = (pos + 1) & mask) {
      int32_t idx = tab[pos];
      if (idx < 0) {
        return nullptr;
      }
      if (luts[size_t(idx)].val == iv) {
        return luts[size_t(idx)].result;
      }
    }
  }
  for (const TIntLut &e : n.int_lut) {
    if (e.val == iv) {
      return e.result;
    }
  }
  return nullptr;
}

TypePlan *compile_plan(PyObject *type) {
  PyObject *desc = PyObject_CallOneArg(typed_describe, type);
  if (desc == nullptr) {
    return nullptr;
  }
  TypePlan *plan = new (std::nothrow) TypePlan();
  if (plan == nullptr) {
    Py_DECREF(desc);
    PyErr_NoMemory();
    return nullptr;
  }
  plan->desc = desc;
  plan->root = int32_t(PyLong_AsLong(PyTuple_GET_ITEM(desc, 0)));
  PyObject *nodes = PyTuple_GET_ITEM(desc, 1);
  Py_ssize_t count = PyTuple_GET_SIZE(nodes);
  plan->nodes.resize(size_t(count));
  static const struct {
    const char *name;
    TKind kind;
  } kinds[] = {{"any", TKind::Any},           {"none", TKind::None},
               {"bool", TKind::Bool},         {"int", TKind::Int},
               {"float", TKind::Float},       {"str", TKind::Str},
               {"optional", TKind::Optional}, {"union", TKind::Union},
               {"literal", TKind::Literal},   {"enum", TKind::Enum},
               {"list", TKind::List},         {"set", TKind::Set},
               {"frozenset", TKind::FrozenSet}, {"vartuple", TKind::VarTuple},
               {"tuple", TKind::Tuple},       {"dict", TKind::Dict},
               {"dataclass", TKind::Dataclass}, {"typeddict", TKind::TypedDict},
               {"namedtuple", TKind::NamedTuple}};
  for (Py_ssize_t i = 0; i < count; i++) {
    PyObject *t = PyTuple_GET_ITEM(nodes, i);
    TNode &n = plan->nodes[size_t(i)];
    const char *name = PyUnicode_AsUTF8(PyTuple_GET_ITEM(t, 0));
    for (auto &k : kinds) {
      if (strcmp(name, k.name) == 0) {
        n.kind = k.kind;
      }
    }
    long m = PyLong_AsLong(PyTuple_GET_ITEM(t, 1));
    n.mask = uint8_t(m & 0xFF);
    n.shown = uint8_t(m >> 8);
    switch (n.kind) {
    case TKind::Optional:
    case TKind::List:
    case TKind::Set:
    case TKind::FrozenSet:
    case TKind::VarTuple:
    case TKind::Dict:
      n.child = int32_t(PyLong_AsLong(PyTuple_GET_ITEM(t, 2)));
      break;
    case TKind::Union: {
      PyObject *table = PyTuple_GET_ITEM(t, 2);
      for (int k = 0; k < 7; k++) {
        n.dispatch[k] = int32_t(PyLong_AsLong(PyTuple_GET_ITEM(table, k)));
      }
      break;
    }
    case TKind::Literal: {
      n.values = PyTuple_GET_ITEM(t, 2);
      n.bools = PyTuple_GET_ITEM(t, 3);
      PyObject *it = PyObject_GetIter(n.values);
      if (it != nullptr) {
        PyObject *item;
        while ((item = PyIter_Next(it)) != nullptr) {
          compile_lut_entry(n, item, item, false);
          Py_DECREF(item);
        }
        Py_DECREF(it);
      }
      PyErr_Clear();
      if (PySet_Contains(n.bools, Py_False) == 1) {
        n.bool_lut[0] = Py_False;
      }
      if (PySet_Contains(n.bools, Py_True) == 1) {
        n.bool_lut[1] = Py_True;
      }
      finalize_luts(n);
      break;
    }
    case TKind::Enum: {
      n.cls = PyTuple_GET_ITEM(t, 2);
      n.values = PyTuple_GET_ITEM(t, 3);
      Py_ssize_t pos = 0;
      PyObject *k, *v;
      while (PyDict_Next(n.values, &pos, &k, &v)) {
        compile_lut_entry(n, k, v, true);
      }
      finalize_luts(n);
      break;
    }
    case TKind::Tuple: {
      PyObject *items = PyTuple_GET_ITEM(t, 2);
      for (Py_ssize_t k = 0; k < PyTuple_GET_SIZE(items); k++) {
        n.items.push_back(int32_t(PyLong_AsLong(PyTuple_GET_ITEM(items, k))));
      }
      break;
    }
    case TKind::Dataclass: {
      n.cls = PyTuple_GET_ITEM(t, 2);
      n.post_init = PyObject_IsTrue(PyTuple_GET_ITEM(t, 4)) == 1;
      PyTypeObject *tp = reinterpret_cast<PyTypeObject *>(n.cls);
      n.use_tp_alloc = (tp->tp_new == PyBaseObject_Type.tp_new && tp->tp_alloc != nullptr &&
                        !(tp->tp_flags & Py_TPFLAGS_IS_ABSTRACT));
      if (!compile_fields(n, PyTuple_GET_ITEM(t, 3), true)) {
        delete plan;
        return nullptr;
      }
      break;
    }
    case TKind::TypedDict:
      n.cls = PyTuple_GET_ITEM(t, 2);
      if (!compile_fields(n, PyTuple_GET_ITEM(t, 3), false)) {
        delete plan;
        return nullptr;
      }
      break;
    case TKind::NamedTuple: {
      n.cls = PyTuple_GET_ITEM(t, 2);
      PyObject *items = PyTuple_GET_ITEM(t, 3);
      for (Py_ssize_t k = 0; k < PyTuple_GET_SIZE(items); k++) {
        n.items.push_back(int32_t(PyLong_AsLong(PyTuple_GET_ITEM(items, k))));
      }
      n.defaults = PyTuple_GET_ITEM(t, 4);
      break;
    }
    default:
      break;
    }
  }
  return plan;
}

// A new reference to the capsule holding the plan of type.
PyObject *get_plan(PyObject *type) {
  if (!typed_init()) {
    return nullptr;
  }
  PyObject *capsule = nullptr;
  bool hashable = true;
#if PY_VERSION_HEX >= 0x030D0000
  int found = PyDict_GetItemRef(typed_cache, type, &capsule);
  if (found < 0) {
    if (!PyErr_ExceptionMatches(PyExc_TypeError)) {
      return nullptr;
    }
    PyErr_Clear(); // unhashable: not cached
    hashable = false;
  }
#else
  capsule = Py_XNewRef(PyDict_GetItemWithError(typed_cache, type));
  if (capsule == nullptr && PyErr_Occurred()) {
    if (!PyErr_ExceptionMatches(PyExc_TypeError)) {
      return nullptr;
    }
    PyErr_Clear();
    hashable = false;
  }
#endif
  if (capsule != nullptr) {
    return capsule;
  }
  TypePlan *plan = compile_plan(type);
  if (plan == nullptr) {
    return nullptr;
  }
  capsule = PyCapsule_New(plan, nullptr, typed_plan_free);
  if (capsule == nullptr) {
    delete plan;
    return nullptr;
  }
  if (hashable) {
    // The cache keeps its types alive: a program that makes types as it
    // runs would grow it without end, so it starts over when full.
    if (PyDict_Size(typed_cache) >= TYPED_CACHE_MAX) {
      PyDict_Clear(typed_cache);
    }
    PyObject *kept = PyDict_SetDefault(typed_cache, type, capsule); // borrowed
    if (kept == nullptr) {
      Py_DECREF(capsule);
      return nullptr;
    }
    Py_SETREF(capsule, Py_NewRef(kept));
  }
  return capsule;
}

inline const TypePlan &plan_of(PyObject *capsule) {
  return *static_cast<const TypePlan *>(PyCapsule_GetPointer(capsule, nullptr));
}

// Where a validation error happened, innermost first.
struct PathItem {
  const char *key; // nullptr for an index
  size_t n;        // the key's length, or the index
};

inline PathItem key_item(const char *s, size_t len) {
  return s != nullptr ? PathItem{s, len} : PathItem{"?", 1};
}

struct TypedError {
  std::string msg;   // our message (no Python exception set), when ours
  bool ours = false;
  std::vector<PathItem> path;

  void set(std::string m) {
    msg = std::move(m);
    ours = true;
  }
};

// The source of the values: the tape of a document...
struct TapeSource {
  using Ref = size_t;
  static constexpr bool unbounded_depth = false; // simdjson's depth limit
  Builder b;
  explicit TapeSource(const document &doc) : b(doc) {}

  int kind(size_t i) const {
    switch (uint8_t(b.tape[i] >> 56)) {
    case 'n':
      return 0;
    case 't':
    case 'f':
      return 1;
    case 'l':
    case 'u':
    case 'Z':
      return 2;
    case 'd':
      return 3;
    case '"':
      return 4;
    case '[':
      return 5;
    default:
      return 6;
    }
  }
  PyObject *any(size_t i) { return b.build(i); }
  PyObject *real(size_t i) {
    uint64_t word = b.tape[i];
    switch (uint8_t(word >> 56)) {
    case 'd': {
      double v;
      memcpy(&v, &b.tape[i + 1], 8);
      return PyFloat_FromDouble(v);
    }
    case 'l': {
      int64_t v;
      memcpy(&v, &b.tape[i + 1], 8);
      return PyFloat_FromDouble(double(v));
    }
    case 'u':
      return PyFloat_FromDouble(double(b.tape[i + 1]));
    default: { // a big integer
      PyObject *n = b.build(i);
      PyObject *f = n ? PyNumber_Float(n) : nullptr;
      Py_XDECREF(n);
      return f;
    }
    }
  }
  size_t length(size_t i) const { return count_of(b.tape, i); }
  template <class F> bool elements(size_t i, F &&f) {
    size_t end = size_t(b.tape[i] & 0xFFFFFFFF) - 1;
    size_t k = 0;
    for (size_t j = i + 1; j < end; j = skip(b.tape, j), k++) {
      if (!f(k, j)) {
        return false;
      }
    }
    return true;
  }
  // f(key, key_len, key_ref, value)
  template <class F> bool members(size_t i, F &&f) {
    size_t end = size_t(b.tape[i] & 0xFFFFFFFF) - 1;
    for (size_t j = i + 1; j < end; j = skip(b.tape, j + 1)) {
      size_t len;
      const char *s = b.str_at(b.tape[j], &len);
      if (!f(s, len, j, j + 1)) {
        return false;
      }
    }
    return true;
  }
  PyObject *key(size_t j) {
    size_t len;
    const char *s = b.str_at(b.tape[j], &len);
    return make_key(b.keys, s, len);
  }
};

// ... or the Python objects that json made.
struct PySource {
  using Ref = PyObject *;
  static constexpr bool unbounded_depth = true;
  int kind(PyObject *o) const {
    if (o == Py_None) {
      return 0;
    }
    if (PyBool_Check(o)) {
      return 1;
    }
    if (PyLong_Check(o)) {
      return 2;
    }
    if (PyFloat_Check(o)) {
      return 3;
    }
    if (PyUnicode_Check(o)) {
      return 4;
    }
    if (PyList_Check(o)) {
      return 5;
    }
    return 6;
  }
  PyObject *any(PyObject *o) { return Py_NewRef(o); }
  PyObject *real(PyObject *o) { return PyNumber_Float(o); }
  size_t length(PyObject *o) const {
    return size_t(PyList_Check(o) ? PyList_GET_SIZE(o) : PyDict_GET_SIZE(o));
  }
  template <class F> bool elements(PyObject *o, F &&f) {
    for (Py_ssize_t k = 0; k < PyList_GET_SIZE(o); k++) {
      if (!f(size_t(k), PyList_GET_ITEM(o, k))) {
        return false;
      }
    }
    return true;
  }
  template <class F> bool members(PyObject *o, F &&f) {
    Py_ssize_t pos = 0;
    PyObject *k, *v;
    while (PyDict_Next(o, &pos, &k, &v)) {
      Py_ssize_t len;
      const char *s = PyUnicode_AsUTF8AndSize(k, &len);
      if (s == nullptr) {
        // A lone surrogate: no field has this key, a dict keeps it as it is.
        if (!PyErr_ExceptionMatches(PyExc_UnicodeEncodeError)) {
          return false;
        }
        PyErr_Clear();
        len = 0;
      }
      if (!f(s, size_t(len), k, v)) {
        return false;
      }
    }
    return true;
  }
  PyObject *key(PyObject *k) { return Py_NewRef(k); }
};

// s is nullptr for a key that UTF-8 cannot encode: it matches no field.
inline size_t find_field(const TNode &n, const char *s, size_t len, size_t guess) {
  size_t nf = n.fields.size();
  if (s == nullptr) {
    return nf;
  }
  if (guess < nf && n.fields[guess].key_len == len && memcmp(n.fields[guess].key, s, len) == 0) {
    return guess;
  }
  if (!n.has_long_field && (len >= 64 || !(n.field_len_mask & (uint64_t(1) << len)))) {
    return nf;
  }
  if (!n.field_table.empty()) {
    uint32_t h = hash_bytes32(s, len);
    const TFieldSlot *tab = n.field_table.data();
    size_t mask = n.field_table_mask;
    for (size_t pos = h & mask;; pos = (pos + 1) & mask) {
      int32_t f = tab[pos].field;
      if (f < 0) {
        return nf;
      }
      if (tab[pos].hash == h && n.fields[size_t(f)].key_len == len &&
          memcmp(n.fields[size_t(f)].key, s, len) == 0) {
        return size_t(f);
      }
    }
  }
  for (size_t f = 0; f < nf; f++) {
    if (n.fields[f].key_len == len && memcmp(n.fields[f].key, s, len) == 0) {
      return f;
    }
  }
  return nf;
}

// The values of the fields of an object, by field.
struct FieldValues {
  PyObject *small[16];
  std::vector<PyObject *> big;
  PyObject **v;
  size_t n;
  explicit FieldValues(size_t count) : n(count) {
    if (count <= 16) {
      v = small;
    } else {
      big.resize(count);
      v = big.data();
    }
    for (size_t f = 0; f < count; f++) {
      v[f] = nullptr;
    }
  }
  ~FieldValues() {
    for (size_t f = 0; f < n; f++) {
      Py_XDECREF(v[f]);
    }
  }
};

template <class Src> struct TypedDecoder {
  const TypePlan &plan;
  Src &src;
  TypedError &err;
  using Ref = typename Src::Ref;

  PyObject *expected(const TNode &n, int k) {
    std::string m = "Expected `";
    bool first = true;
    for (int j = 0; j < 7; j++) {
      if (n.shown >> j & 1) {
        m += first ? "" : " | ";
        m += json_kind_names[j];
        first = false;
      }
    }
    m += "`, got `";
    m += json_kind_names[k];
    m += "`";
    err.set(std::move(m));
    return nullptr;
  }

  PyObject *invalid_value(PyObject *x) {
    PyObject *r = PyObject_Repr(x);
    Py_DECREF(x);
    const char *s = r ? PyUnicode_AsUTF8(r) : nullptr;
    if (s == nullptr) {
      Py_XDECREF(r);
      return nullptr;
    }
    err.set(std::string("Invalid value ") + s);
    Py_DECREF(r);
    return nullptr;
  }

  FSJ_ALWAYS_INLINE PyObject *decode(int32_t ni, Ref v) {
    int k = src.kind(v);
    if (!Src::unbounded_depth || k < 5) {
      return decode_as(ni, k, v);
    }
    // An array or an object from json: one level deeper in a document that
    // may nest past simdjson's depth limit (which bounds the tape). The C
    // stack is checked as json checks it, once per level.
    if (Py_EnterRecursiveCall(" while decoding a typed value")) {
      return nullptr;
    }
    PyObject *r = decode_as(ni, k, v);
    Py_LeaveRecursiveCall();
    return r;
  }

  // v, of JSON kind k, as node ni (an optional or a union passes it on).
  PyObject *decode_as(int32_t ni, int k, Ref v) {
    const TNode &n = plan.nodes[size_t(ni)];
    if (!(n.mask >> k & 1)) {
      return expected(n, k);
    }
    switch (n.kind) {
    case TKind::Any:
      return src.any(v);
    case TKind::None:
      Py_RETURN_NONE;
    case TKind::Bool:
      if constexpr (std::is_same_v<Src, TapeSource>) {
        return Py_NewRef(uint8_t(src.b.tape[v] >> 56) == 't' ? Py_True : Py_False);
      } else {
        return src.any(v);
      }
    case TKind::Int:
      if constexpr (std::is_same_v<Src, TapeSource>) {
        uint64_t word = src.b.tape[v];
        uint8_t t = uint8_t(word >> 56);
        if (t == 'l') {
          int64_t iv;
          memcpy(&iv, &src.b.tape[v + 1], 8);
          return PyLong_FromLongLong(iv);
        }
        if (t == 'u') {
          return PyLong_FromUnsignedLongLong(src.b.tape[v + 1]);
        }
        size_t slen;
        const char *s = src.b.str_at(word, &slen);
        return make_bigint(s, slen);
      } else {
        return src.any(v);
      }
    case TKind::Str:
      if constexpr (std::is_same_v<Src, TapeSource>) {
        size_t slen;
        const char *s = src.b.str_at(src.b.tape[v], &slen);
        return make_value_str(src.b.values, s, slen);
      } else {
        return src.any(v);
      }
    case TKind::Float: {
      PyObject *r = src.real(v);
      if (r == nullptr && PyErr_ExceptionMatches(PyExc_OverflowError)) {
        PyErr_Clear();
        err.set("Integer out of range for `float`");
      }
      return r;
    }
    case TKind::Optional:
      return k == 0 ? Py_NewRef(Py_None) : decode_as(n.child, k, v);
    case TKind::Union:
      return decode_as(n.dispatch[k], k, v);
    case TKind::Literal: {
      if constexpr (std::is_same_v<Src, TapeSource>) {
        if (k == 0 && n.none_lut != nullptr) {
          return Py_NewRef(n.none_lut);
        }
        if (k == 1) {
          PyObject *res = n.bool_lut[uint8_t(src.b.tape[v] >> 56) == 't' ? 1 : 0];
          if (res != nullptr) {
            return Py_NewRef(res);
          }
        } else if (k == 4 && !n.str_lut.empty()) {
          size_t slen;
          const char *s = src.b.str_at(src.b.tape[v], &slen);
          if (PyObject *res = lookup_str_lut(n, s, slen)) {
            return Py_NewRef(res);
          }
        } else if (k == 2 && !n.int_lut.empty() && uint8_t(src.b.tape[v] >> 56) == 'l') {
          int64_t iv;
          memcpy(&iv, &src.b.tape[v + 1], 8);
          if (PyObject *res = lookup_int_lut(n, iv)) {
            return Py_NewRef(res);
          }
        }
      }
      PyObject *x = src.any(v);
      if (x == nullptr) {
        return nullptr;
      }
      int c = PySet_Contains(k == 1 ? n.bools : n.values, x);
      if (c == 1) {
        return x;
      }
      if (c < 0) {
        Py_DECREF(x);
        return nullptr;
      }
      return invalid_value(x);
    }
    case TKind::Enum: {
      if constexpr (std::is_same_v<Src, TapeSource>) {
        if (k == 0 && n.none_lut != nullptr) {
          return Py_NewRef(n.none_lut);
        }
        if (k == 1) {
          PyObject *res = n.bool_lut[uint8_t(src.b.tape[v] >> 56) == 't' ? 1 : 0];
          if (res != nullptr) {
            return Py_NewRef(res);
          }
        } else if (k == 4 && !n.str_lut.empty()) {
          size_t slen;
          const char *s = src.b.str_at(src.b.tape[v], &slen);
          if (PyObject *res = lookup_str_lut(n, s, slen)) {
            return Py_NewRef(res);
          }
        } else if (k == 2 && !n.int_lut.empty() && uint8_t(src.b.tape[v] >> 56) == 'l') {
          int64_t iv;
          memcpy(&iv, &src.b.tape[v + 1], 8);
          if (PyObject *res = lookup_int_lut(n, iv)) {
            return Py_NewRef(res);
          }
        }
      }
      PyObject *x = src.any(v);
      if (x == nullptr) {
        return nullptr;
      }
      PyObject *m = PyDict_GetItemWithError(n.values, x); // borrowed
      if (m != nullptr) {
        Py_DECREF(x);
        return Py_NewRef(m);
      }
      if (PyErr_Occurred()) {
        Py_DECREF(x);
        return nullptr;
      }
      // Lets the enum's _missing_ decide.
      m = PyObject_CallOneArg(n.cls, x);
      if (m == nullptr && PyErr_ExceptionMatches(PyExc_ValueError)) {
        PyErr_Clear();
        return invalid_value(x);
      }
      Py_DECREF(x);
      return m;
    }
    case TKind::List:
    case TKind::VarTuple: {
      size_t len = src.length(v);
      bool list = n.kind == TKind::List;
      PyObject *out = list ? PyList_New(Py_ssize_t(len)) : PyTuple_New(Py_ssize_t(len));
      if (out == nullptr) {
        return nullptr;
      }
      if constexpr (std::is_same_v<Src, TapeSource>) {
        if (list) {
          const TNode &cn = plan.nodes[size_t(n.child)];
          const uint64_t *tape = src.b.tape;
          size_t end = size_t(tape[v] & 0xFFFFFFFF) - 1;
          if (cn.kind == TKind::Int) {
            size_t j = 0;
            for (size_t pos = v + 1; pos < end; j++) {
              uint64_t word = tape[pos];
              uint8_t t = uint8_t(word >> 56);
              PyObject *x;
              if (t == 'l') {
                int64_t iv;
                memcpy(&iv, &tape[pos + 1], 8);
                pos += 2;
                x = PyLong_FromLongLong(iv);
              } else if (t == 'u') {
                uint64_t uv = tape[pos + 1];
                pos += 2;
                x = PyLong_FromUnsignedLongLong(uv);
              } else if (t == 'Z') {
                size_t slen;
                const char *s = src.b.str_at(word, &slen);
                pos++;
                x = make_bigint(s, slen);
              } else {
                expected(cn, src.kind(pos));
                err.path.push_back({nullptr, j});
                Py_DECREF(out);
                return nullptr;
              }
              if (x == nullptr) {
                err.path.push_back({nullptr, j});
                Py_DECREF(out);
                return nullptr;
              }
              PyList_SET_ITEM(out, Py_ssize_t(j), x);
            }
            return out;
          }
          if (cn.kind == TKind::Float) {
            size_t j = 0;
            for (size_t pos = v + 1; pos < end; j++) {
              uint64_t word = tape[pos];
              uint8_t t = uint8_t(word >> 56);
              PyObject *x;
              if (t == 'd') {
                double dv;
                memcpy(&dv, &tape[pos + 1], 8);
                pos += 2;
                x = PyFloat_FromDouble(dv);
              } else if (t == 'l') {
                int64_t iv;
                memcpy(&iv, &tape[pos + 1], 8);
                pos += 2;
                x = PyFloat_FromDouble(double(iv));
              } else if (t == 'u') {
                uint64_t uv = tape[pos + 1];
                pos += 2;
                x = PyFloat_FromDouble(double(uv));
              } else if (t == 'Z') {
                x = src.real(pos);
                pos++;
                if (x == nullptr && PyErr_ExceptionMatches(PyExc_OverflowError)) {
                  PyErr_Clear();
                  err.set("Integer out of range for `float`");
                }
              } else {
                expected(cn, src.kind(pos));
                err.path.push_back({nullptr, j});
                Py_DECREF(out);
                return nullptr;
              }
              if (x == nullptr) {
                err.path.push_back({nullptr, j});
                Py_DECREF(out);
                return nullptr;
              }
              PyList_SET_ITEM(out, Py_ssize_t(j), x);
            }
            return out;
          }
          if (cn.kind == TKind::Str) {
            size_t j = 0;
            KeyCacheEntry *vc = src.b.values;
            for (size_t pos = v + 1; pos < end; j++) {
              uint64_t word = tape[pos];
              if (uint8_t(word >> 56) != '"') {
                expected(cn, src.kind(pos));
                err.path.push_back({nullptr, j});
                Py_DECREF(out);
                return nullptr;
              }
              size_t slen;
              const char *s = src.b.str_at(word, &slen);
              pos++;
              PyObject *x = make_value_str(vc, s, slen);
              if (x == nullptr) {
                err.path.push_back({nullptr, j});
                Py_DECREF(out);
                return nullptr;
              }
              PyList_SET_ITEM(out, Py_ssize_t(j), x);
            }
            return out;
          }
          if (cn.kind == TKind::Bool) {
            size_t j = 0;
            for (size_t pos = v + 1; pos < end; j++) {
              uint8_t t = uint8_t(tape[pos] >> 56);
              if (t != 't' && t != 'f') {
                expected(cn, src.kind(pos));
                err.path.push_back({nullptr, j});
                Py_DECREF(out);
                return nullptr;
              }
              pos++;
              PyList_SET_ITEM(out, Py_ssize_t(j), Py_NewRef(t == 't' ? Py_True : Py_False));
            }
            return out;
          }
        }
      }
      bool ok = src.elements(v, [&](size_t j, Ref e) {
        PyObject *x = decode(n.child, e);
        if (x == nullptr) {
          err.path.push_back({nullptr, j});
          return false;
        }
        if (list) {
          PyList_SET_ITEM(out, Py_ssize_t(j), x);
        } else {
          PyTuple_SET_ITEM(out, Py_ssize_t(j), x);
        }
        return true;
      });
      if (!ok) {
        Py_DECREF(out);
        return nullptr;
      }
      return out;
    }
    case TKind::Tuple:
    case TKind::NamedTuple:
      return decode_tuple(n, v);
    case TKind::Set:
    case TKind::FrozenSet: {
      PyObject *out = n.kind == TKind::Set ? PySet_New(nullptr) : PyFrozenSet_New(nullptr);
      if (out == nullptr) {
        return nullptr;
      }
      bool ok = src.elements(v, [&](size_t j, Ref e) {
        PyObject *x = decode(n.child, e);
        int rc = x == nullptr ? -1 : PySet_Add(out, x);
        Py_XDECREF(x);
        if (rc < 0) {
          err.path.push_back({nullptr, j});
          return false;
        }
        return true;
      });
      if (!ok) {
        Py_DECREF(out);
        return nullptr;
      }
      return out;
    }
    case TKind::Dict: {
      size_t count = src.length(v);
      PyObject *out = count > 5 ? _PyDict_NewPresized(Py_ssize_t(count)) : PyDict_New();
      if (out == nullptr) {
        return nullptr;
      }
      if constexpr (std::is_same_v<Src, TapeSource>) {
        const TNode &cn = plan.nodes[size_t(n.child)];
        if (cn.kind == TKind::Str || cn.kind == TKind::Int) {
          const uint64_t *tape = src.b.tape;
          size_t end = size_t(tape[v] & 0xFFFFFFFF) - 1;
          KeyCacheEntry *kc = src.b.keys;
          KeyCacheEntry *vc = src.b.values;
          for (size_t j = v + 1; j < end;) {
            size_t klen;
            const char *ks = src.b.str_at(tape[j], &klen);
            size_t vi = j + 1;
            uint64_t vw = tape[vi];
            uint8_t vt = uint8_t(vw >> 56);
            PyObject *x;
            if (cn.kind == TKind::Str) {
              if (vt != '"') {
                expected(cn, src.kind(vi));
                err.path.push_back(key_item(ks, klen));
                Py_DECREF(out);
                return nullptr;
              }
              size_t vlen;
              const char *vs = src.b.str_at(vw, &vlen);
              x = make_value_str(vc, vs, vlen);
              j = vi + 1;
            } else {
              if (vt == 'l') {
                int64_t iv;
                memcpy(&iv, &tape[vi + 1], 8);
                x = PyLong_FromLongLong(iv);
                j = vi + 2;
              } else if (vt == 'u') {
                x = PyLong_FromUnsignedLongLong(tape[vi + 1]);
                j = vi + 2;
              } else if (vt == 'Z') {
                size_t vlen;
                const char *vs = src.b.str_at(vw, &vlen);
                x = make_bigint(vs, vlen);
                j = vi + 1;
              } else {
                expected(cn, src.kind(vi));
                err.path.push_back(key_item(ks, klen));
                Py_DECREF(out);
                return nullptr;
              }
            }
            if (x == nullptr) {
              err.path.push_back(key_item(ks, klen));
              Py_DECREF(out);
              return nullptr;
            }
            PyObject *key = make_key(kc, ks, klen);
            int rc = key == nullptr ? -1
                                    : new_dict_set_item(out, key, x,
                                                        reinterpret_cast<PyASCIIObject *>(key)->hash);
            Py_XDECREF(key);
            Py_DECREF(x);
            if (rc != 0) {
              Py_DECREF(out);
              return nullptr;
            }
          }
          return out;
        }
      }
      bool ok = src.members(v, [&](const char *s, size_t len, Ref kr, Ref e) {
        PyObject *x = decode(n.child, e);
        if (x == nullptr) {
          err.path.push_back(key_item(s, len));
          return false;
        }
        // The keys come with their hash (make_key, or the keys of a dict).
        PyObject *key = src.key(kr);
        int rc = key == nullptr ? -1
                                : new_dict_set_item(out, key, x,
                                                    reinterpret_cast<PyASCIIObject *>(key)->hash);
        Py_XDECREF(key);
        Py_DECREF(x);
        return rc == 0;
      });
      if (!ok) {
        Py_DECREF(out);
        return nullptr;
      }
      return out;
    }
    case TKind::Dataclass:
    case TKind::TypedDict:
      return decode_object(n, v);
    }
    return nullptr;
  }

  PyObject *decode_tuple(const TNode &n, Ref v) {
    size_t len = src.length(v);
    size_t size = n.items.size();
    size_t ndefaults = n.defaults ? size_t(PyTuple_GET_SIZE(n.defaults)) : 0;
    if (len > size || len + ndefaults < size) {
      std::string m = "Expected `array` of length ";
      m += ndefaults ? std::to_string(size - ndefaults) + " to " + std::to_string(size)
                     : std::to_string(size);
      m += ", got " + std::to_string(len);
      err.set(std::move(m));
      return nullptr;
    }
    PyObject *out = PyTuple_New(Py_ssize_t(size));
    if (out == nullptr) {
      return nullptr;
    }
    bool ok = src.elements(v, [&](size_t j, Ref e) {
      PyObject *x = decode(n.items[j], e);
      if (x == nullptr) {
        err.path.push_back({nullptr, j});
        return false;
      }
      PyTuple_SET_ITEM(out, Py_ssize_t(j), x);
      return true;
    });
    if (!ok) {
      Py_DECREF(out);
      return nullptr;
    }
    for (size_t j = len; j < size; j++) {
      PyTuple_SET_ITEM(out, Py_ssize_t(j),
                       Py_NewRef(PyTuple_GET_ITEM(n.defaults, Py_ssize_t(j - (size - ndefaults)))));
    }
    if (n.kind == TKind::Tuple) {
      return out;
    }
    PyObject *r = PyObject_Call(n.cls, out, nullptr);
    Py_DECREF(out);
    return r;
  }

  PyObject *decode_object(const TNode &n, Ref v) {
    size_t nf = n.fields.size();
    FieldValues vals(nf);
    size_t guess = 0;
    bool ok = src.members(v, [&](const char *s, size_t len, Ref, Ref e) {
      size_t f = find_field(n, s, len, guess);
      if (f == nf) {
        return true; // unknown keys are ignored
      }
      guess = f + 1;
      PyObject *x = decode(n.fields[f].node, e);
      if (x == nullptr) {
        err.path.push_back(key_item(s, len));
        return false;
      }
      Py_XSETREF(vals.v[f], x);
      return true;
    });
    if (!ok) {
      return nullptr;
    }
    for (size_t f = 0; f < nf; f++) {
      if (vals.v[f] != nullptr) {
        continue;
      }
      const TField &tf = n.fields[f];
      switch (tf.dflt_kind) {
      case 0:
        if (tf.node >= 0) {
          err.set(std::string("Object missing required field `") +
                  std::string(tf.key, tf.key_len) + "`");
          return nullptr;
        }
        break;
      case 1:
        vals.v[f] = Py_NewRef(tf.dflt);
        break;
      case 2:
        vals.v[f] = PyObject_CallNoArgs(tf.dflt);
        if (vals.v[f] == nullptr) {
          return nullptr;
        }
        break;
      default: // a key that a TypedDict may omit
        break;
      }
    }
    if (n.kind == TKind::TypedDict) {
      PyObject *out = nf > 5 ? _PyDict_NewPresized(Py_ssize_t(nf)) : PyDict_New();
      if (out == nullptr) {
        return nullptr;
      }
      for (size_t f = 0; f < nf; f++) {
        if (vals.v[f] != nullptr &&
            new_dict_set_item(out, n.fields[f].name, vals.v[f], n.fields[f].hash) < 0) {
          Py_DECREF(out);
          return nullptr;
        }
      }
      return out;
    }
    PyTypeObject *tp = reinterpret_cast<PyTypeObject *>(n.cls);
    PyObject *out = n.use_tp_alloc ? tp->tp_alloc(tp, 0) : tp->tp_new(tp, typed_empty_tuple, nullptr);
    if (out == nullptr) {
      return nullptr;
    }
    // Like the dataclass's __init__, but past a frozen dataclass's __setattr__.
    for (size_t f = 0; f < nf; f++) {
      if (vals.v[f] == nullptr) {
        continue;
      }
      const TField &tf = n.fields[f];
      if (tf.slot_offset >= 0 && Py_IS_TYPE(out, tp)) {
        PyObject **slot =
            reinterpret_cast<PyObject **>(reinterpret_cast<char *>(out) + tf.slot_offset);
        PyObject *old = *slot;
        *slot = vals.v[f];
        vals.v[f] = nullptr; // transferred ownership directly to the slot
        Py_XDECREF(old);
      } else if (PyObject_GenericSetAttr(out, tf.name, vals.v[f]) < 0) {
        Py_DECREF(out);
        return nullptr;
      }
    }
    if (n.post_init) {
      PyObject *r = PyObject_CallMethodNoArgs(out, typed_post_init);
      if (r == nullptr) {
        Py_DECREF(out);
        return nullptr;
      }
      Py_DECREF(r);
    }
    return out;
  }
};

// Raises the error of a failed typed decoding: ours, or a TypeError or
// ValueError from the user's code (__post_init__, an enum's _missing_), as a
// ValidationError with the path. Other exceptions are left as they are.
void raise_typed_error(TypedError &err) {
  std::string msg;
  PyObject *cause = nullptr;
  if (err.ours) {
    msg = err.msg;
  } else {
    if (!PyErr_ExceptionMatches(PyExc_TypeError) && !PyErr_ExceptionMatches(PyExc_ValueError)) {
      return;
    }
    if (PyErr_ExceptionMatches(ValidationError)) {
      return;
    }
    PyObject *t, *tb;
    PyErr_Fetch(&t, &cause, &tb);
    PyErr_NormalizeException(&t, &cause, &tb);
    if (tb != nullptr) {
      PyException_SetTraceback(cause, tb);
    }
    Py_XDECREF(t);
    Py_XDECREF(tb);
    PyObject *s = PyObject_Str(cause);
    const char *c = s ? PyUnicode_AsUTF8(s) : nullptr;
    if (c == nullptr) {
      Py_XDECREF(s);
      Py_DECREF(cause);
      return;
    }
    msg = c;
    Py_DECREF(s);
  }
  if (!err.path.empty()) {
    msg += " - at `$";
    for (size_t i = err.path.size(); i-- > 0;) {
      const PathItem &p = err.path[i];
      if (p.key == nullptr) {
        msg += "[" + std::to_string(p.n) + "]";
      } else {
        msg += ".";
        msg.append(p.key, p.n);
      }
    }
    msg += "`";
  }
  PyObject *m = PyUnicode_DecodeUTF8(msg.data(), Py_ssize_t(msg.size()), "replace");
  PyObject *exc = m ? PyObject_CallOneArg(ValidationError, m) : nullptr;
  Py_XDECREF(m);
  if (exc == nullptr) {
    Py_XDECREF(cause);
    return;
  }
  if (cause != nullptr) {
    PyException_SetCause(exc, cause); // steals cause
  }
  PyErr_SetObject(ValidationError, exc);
  Py_DECREF(exc);
}

// The document on the tape (root at index 1) as an instance of the plan's type.
PyObject *typed_build(const document &doc, PyObject *capsule) {
  const TypePlan &plan = plan_of(capsule);
  TapeSource src(doc);
  TypedError err;
#ifndef Py_GIL_DISABLED
  int gc_was_enabled = PyGC_Disable();
#endif
  PyObject *r = TypedDecoder<TapeSource>{plan, src, err}.decode(plan.root, 1);
#ifndef Py_GIL_DISABLED
  if (gc_was_enabled) {
    PyGC_Enable();
  }
#endif
  if (r == nullptr) {
    raise_typed_error(err);
  }
  return r;
}

// The same, from what json decoded.
PyObject *typed_convert(PyObject *value, PyObject *capsule) {
  const TypePlan &plan = plan_of(capsule);
  PySource src;
  TypedError err;
  PyObject *r = TypedDecoder<PySource>{plan, src, err}.decode(plan.root, value);
  if (r == nullptr) {
    raise_typed_error(err);
  }
  return r;
}
