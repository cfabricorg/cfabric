/* Self-hosted mini-STL prelude sources, injected by the lexer when the
 * corresponding <header> is included. Written in the C++ subset this
 * frontend supports (templates, classes, operators). */
#ifndef CF_CPP_PRELUDE_H
#define CF_CPP_PRELUDE_H

static const char cf_prelude_cstdlib[] =
    "#ifndef __CF_PRELUDE_CSTDLIB\n"
    "#define __CF_PRELUDE_CSTDLIB 1\n"
    "#define EXIT_SUCCESS 0\n"
    "#define EXIT_FAILURE 1\n"
    "#define NULL ((void*)0)\n"
    "#endif\n";

static const char cf_prelude_cstdio[] =
    "#ifndef __CF_PRELUDE_CSTDIO\n"
    "#define __CF_PRELUDE_CSTDIO 1\n"
    "#define EOF (-1)\n"
    "#define NULL ((void*)0)\n"
    "#endif\n";

static const char cf_prelude_utility[] =
    "#ifndef __CF_PRELUDE_UTILITY\n"
    "#define __CF_PRELUDE_UTILITY 1\n"
    "namespace std {\n"
    "template <typename T> void swap(T &a, T &b) { T t = a; a = b; b = t; }\n"
    "template <typename T> T &move(T &x) { return x; }\n"
    "template <typename T> T &&forward(T &x) { return (T &&)x; }\n"
    "template <typename T, typename U> T exchange(T &obj, U &&nv) { T old = obj; obj = (T)nv; return old; }\n"
    "template <typename T> T &&move_if_noexcept(T &x) { return (T &&)x; }\n"
    "template <typename A, typename B> struct pair {\n"
    "  A first; B second;\n"
    "  pair() {}\n"
    "  pair(A a, B b) : first(a), second(b) {}\n"
    "};\n"
    "template <typename A, typename B> pair<A, B> make_pair(A a, B b) { return pair<A, B>(a, b); }\n"
    "}\n"
    "#endif\n";

static const char cf_prelude_algorithm[] =
    "#ifndef __CF_PRELUDE_ALGORITHM\n"
    "#define __CF_PRELUDE_ALGORITHM 1\n"
    "namespace std {\n"
    "template <typename It> void iter_swap(It a, It b) { auto t = *a; *a = *b; *b = t; }\n"
    "template <typename It> It advance_impl(It it, long long n) { while (n > 0) { ++it; --n; } while (n < 0) { --it; ++n; } return it; }\n"
    "template <typename It> void advance(It &it, long long n) { while (n > 0) { ++it; --n; } while (n < 0) { --it; ++n; } }\n"
    "template <typename It> long long distance(It first, It last) { long long n = 0; while (first != last) { ++first; ++n; } return n; }\n"
    "template <typename It, typename T> It find(It first, It last, const T &value) {\n"
    "  while (first != last) { if (*first == value) return first; ++first; }\n"
    "  return last;\n"
    "}\n"
    "template <typename It, typename Pred> It find_if(It first, It last, Pred pred) {\n"
    "  while (first != last) { if (pred(*first)) return first; ++first; }\n"
    "  return last;\n"
    "}\n"
    "template <typename It, typename T> long long count(It first, It last, const T &value) {\n"
    "  long long n = 0; while (first != last) { if (*first == value) ++n; ++first; } return n;\n"
    "}\n"
    "template <typename It, typename Pred> long long count_if(It first, It last, Pred pred) {\n"
    "  long long n = 0; while (first != last) { if (pred(*first)) ++n; ++first; } return n;\n"
    "}\n"
    "template <typename It, typename F> F for_each(It first, It last, F f) {\n"
    "  while (first != last) { f(*first); ++first; } return f;\n"
    "}\n"
    "template <typename It, typename T> void fill(It first, It last, const T &value) {\n"
    "  while (first != last) { *first = value; ++first; }\n"
    "}\n"
    "template <typename It, typename Size, typename T> It fill_n(It first, Size n, const T &value) {\n"
    "  while (n > 0) { *first = value; ++first; --n; } return first;\n"
    "}\n"
    "template <typename It1, typename It2> bool equal(It1 first1, It1 last1, It2 first2) {\n"
    "  while (first1 != last1) { if (!(*first1 == *first2)) return false; ++first1; ++first2; }\n"
    "  return true;\n"
    "}\n"
    "template <typename T> const T &min(const T &a, const T &b) { return b < a ? b : a; }\n"
    "template <typename T> const T &max(const T &a, const T &b) { return a < b ? b : a; }\n"
    "template <typename T, typename Cmp> const T &min(const T &a, const T &b, Cmp cmp) { return cmp(b, a) ? b : a; }\n"
    "template <typename T, typename Cmp> const T &max(const T &a, const T &b, Cmp cmp) { return cmp(a, b) ? b : a; }\n"
    "template <typename T> T max(std::initializer_list<T> il) { const T *b = il.begin(); const T *i = b + 1; while (i != il.end()) { if (*b < *i) b = i; ++i; } return *b; }\n"
    "template <typename T> T min(std::initializer_list<T> il) { const T *b = il.begin(); const T *i = b + 1; while (i != il.end()) { if (*i < *b) b = i; ++i; } return *b; }\n"
    "template <typename T, typename Cmp> T max(std::initializer_list<T> il, Cmp cmp) { const T *b = il.begin(); const T *i = b + 1; while (i != il.end()) { if (cmp(*b, *i)) b = i; ++i; } return *b; }\n"
    "template <typename T, typename Cmp> T min(std::initializer_list<T> il, Cmp cmp) { const T *b = il.begin(); const T *i = b + 1; while (i != il.end()) { if (cmp(*i, *b)) b = i; ++i; } return *b; }\n"
    "template <typename T> std::pair<const T &, const T &> minmax(const T &a, const T &b) { return (b < a) ? std::pair<const T &, const T &>(b, a) : std::pair<const T &, const T &>(a, b); }\n"
    "template <typename T, typename Cmp> std::pair<const T &, const T &> minmax(const T &a, const T &b, Cmp cmp) { return cmp(b, a) ? std::pair<const T &, const T &>(b, a) : std::pair<const T &, const T &>(a, b); }\n"
    "template <typename It> It min_element(It first, It last) {\n"
    "  if (first == last) return last;\n"
    "  It best = first; ++first;\n"
    "  while (first != last) { if (*first < *best) best = first; ++first; }\n"
    "  return best;\n"
    "}\n"
    "template <typename It> It max_element(It first, It last) {\n"
    "  if (first == last) return last;\n"
    "  It best = first; ++first;\n"
    "  while (first != last) { if (*best < *first) best = first; ++first; }\n"
    "  return best;\n"
    "}\n"
    "template <typename It> void reverse(It first, It last) {\n"
    "  while (first != last) {\n"
    "    --last;\n"
    "    if (first == last) break;\n"
    "    auto t = *first; *first = *last; *last = t;\n"
    "    ++first;\n"
    "  }\n"
    "}\n"
    "template <typename It> void sort(It first, It last) {\n"
    "  for (It i = first; i != last; ++i) {\n"
    "    It j = i;\n"
    "    while (j != first) { It prev = j; --prev; if (*prev <= *j) break; auto t = *prev; *prev = *j; *j = t; --j; }\n"
    "  }\n"
    "}\n"
    "template <typename It, typename Cmp> void sort(It first, It last, Cmp cmp) {\n"
    "  for (It i = first; i != last; ++i) {\n"
    "    It j = i;\n"
    "    while (j != first) { It prev = j; --prev; if (!cmp(*j, *prev)) break; auto t = *prev; *prev = *j; *j = t; --j; }\n"
    "  }\n"
    "}\n"
    "template <typename It, typename T> It lower_bound(It first, It last, const T &value) {\n"
    "  while (first != last) {\n"
    "    long long n = 0; { It t = first; while (t != last) { ++t; ++n; } }\n"
    "    if (n == 0) break;\n"
    "    long long half = n / 2;\n"
    "    It mid = first; while (half > 0) { ++mid; --half; }\n"
    "    if (*mid < value) { first = mid; ++first; } else { last = mid; }\n"
    "  }\n"
    "  return first;\n"
    "}\n"
    "template <typename It, typename T> bool binary_search(It first, It last, const T &value) {\n"
    "  It it = lower_bound(first, last, value);\n"
    "  return it != last && !(*it < value) && !(value < *it);\n"
    "}\n"
    "}\n"
    "#endif\n";

static const char cf_prelude_numeric[] =
    "#ifndef __CF_PRELUDE_NUMERIC\n"
    "#define __CF_PRELUDE_NUMERIC 1\n"
    "namespace std {\n"
    "template <typename It, typename T> T accumulate(It first, It last, T init) {\n"
    "  while (first != last) { init = init + *first; ++first; }\n"
    "  return init;\n"
    "}\n"
    "template <typename It, typename T> T iota(It first, It last, T value) {\n"
    "  while (first != last) { *first = value; ++first; ++value; }\n"
    "  return value;\n"
    "}\n"
    "}\n"
    "#endif\n";

static const char cf_prelude_functional[] =
    "#ifndef __CF_PRELUDE_FUNCTIONAL\n"
    "#define __CF_PRELUDE_FUNCTIONAL 1\n"
    "namespace std {\n"
    "template <typename T> struct greater { bool operator()(const T &a, const T &b) const { return a > b; } };\n"
    "template <typename T> struct less { bool operator()(const T &a, const T &b) const { return a < b; } };\n"
    "template <typename T> struct greater_equal { bool operator()(const T &a, const T &b) const { return a >= b; } };\n"
    "template <typename T> struct less_equal { bool operator()(const T &a, const T &b) const { return a <= b; } };\n"
    "template <typename T> struct equal_to { bool operator()(const T &a, const T &b) const { return a == b; } };\n"
    "template <typename T> struct not_equal_to { bool operator()(const T &a, const T &b) const { return a != b; } };\n"
    "template <typename T> struct plus { T operator()(const T &a, const T &b) const { return a + b; } };\n"
    "template <typename T> struct minus { T operator()(const T &a, const T &b) const { return a - b; } };\n"
    "template <typename T> struct multiplies { T operator()(const T &a, const T &b) const { return a * b; } };\n"
    "template <typename T> struct divides { T operator()(const T &a, const T &b) const { return a / b; } };\n"
    "template <typename T> struct modulus { T operator()(const T &a, const T &b) const { return a % b; } };\n"
    "template <typename T> struct negate { T operator()(const T &a) const { return -a; } };\n"
    "template <typename T> struct logical_and { bool operator()(const T &a, const T &b) const { return a && b; } };\n"
    "template <typename T> struct logical_or { bool operator()(const T &a, const T &b) const { return a || b; } };\n"
    "template <typename T> struct logical_not { bool operator()(const T &a) const { return !a; } };\n"
    "template <typename T> struct hash { typedef T argument_type; typedef unsigned long result_type; unsigned long operator()(const T &x) const { return 0; } };\n"
    "namespace placeholders {\n"
    "integral_constant<int, 1> _1;\n"
    "integral_constant<int, 2> _2;\n"
    "integral_constant<int, 3> _3;\n"
    "integral_constant<int, 4> _4;\n"
    "integral_constant<int, 5> _5;\n"
    "integral_constant<int, 6> _6;\n"
    "integral_constant<int, 7> _7;\n"
    "integral_constant<int, 8> _8;\n"
    "integral_constant<int, 9> _9;\n"
    "integral_constant<int, 10> _10;\n"
    "}\n"
    "}\n"
    "#endif\n";

static const char cf_prelude_stdarg[] =
    "#ifndef __CF_PRELUDE_STDARG\n"
    "#define __CF_PRELUDE_STDARG 1\n"
    "struct __cf_va_list { unsigned int gp_offset; unsigned int fp_offset; void *gp_base; void *fp_base; };\n"
    "typedef __cf_va_list va_list;\n"
    "namespace std { using ::va_list; }\n"
    "#endif\n";

static const char cf_prelude_type_traits[] =
    "#ifndef __CF_PRELUDE_TYPE_TRAITS\n"
    "#define __CF_PRELUDE_TYPE_TRAITS 1\n"
    "namespace std {\n"
    "template <typename T, T V> struct integral_constant { static const T value = V; typedef T value_type; constexpr T operator()() const { return value; } };\n"
    "typedef integral_constant<bool, true> true_type;\n"
    "typedef integral_constant<bool, false> false_type;\n"
    "template <typename T, typename U> struct is_same { static const bool value = false; };\n"
    "template <typename T> struct is_same<T, T> { static const bool value = true; };\n"
    "template <typename T> struct is_pointer { static const bool value = false; };\n"
    "template <typename T> struct is_pointer<T *> { static const bool value = true; };\n"
    "template <typename T> struct is_lvalue_reference { static const bool value = false; };\n"
    "template <typename T> struct is_lvalue_reference<T &> { static const bool value = true; };\n"
    "template <typename T> struct is_rvalue_reference { static const bool value = false; };\n"
    "template <typename T> struct is_rvalue_reference<T &&> { static const bool value = true; };\n"
    "template <typename T> struct is_reference { static const bool value = false; };\n"
    "template <typename T> struct is_reference<T &> { static const bool value = true; };\n"
    "template <typename T> struct is_reference<T &&> { static const bool value = true; };\n"
    "template <typename T> struct is_const { static const bool value = false; };\n"
    "template <typename T> struct is_const<const T> { static const bool value = true; };\n"
    "template <typename T> struct is_volatile { static const bool value = false; };\n"
    "template <typename T> struct is_volatile<volatile T> { static const bool value = true; };\n"
    "template <typename T> struct remove_reference { typedef T type; };\n"
    "template <typename T> struct remove_reference<T &> { typedef T type; };\n"
    "template <typename T> struct remove_reference<T &&> { typedef T type; };\n"
    "template <typename T> struct remove_const { typedef T type; };\n"
    "template <typename T> struct remove_const<const T> { typedef T type; };\n"
    "template <typename T> struct remove_volatile { typedef T type; };\n"
    "template <typename T> struct remove_volatile<volatile T> { typedef T type; };\n"
    "template <typename T> struct add_lvalue_reference { typedef T &type; };\n"
    "template <typename T> struct add_rvalue_reference { typedef T &&type; };\n"
    "template <typename T> struct remove_pointer { typedef T type; };\n"
    "template <typename T> struct remove_pointer<T *> { typedef T type; };\n"
    "}\n"
    "#endif\n";

static const char cf_prelude_iterator[] =
    "#ifndef __CF_PRELUDE_ITERATOR\n"
    "#define __CF_PRELUDE_ITERATOR 1\n"
    "namespace std {\n"
    "template <typename It> It next(It it, long long n = 1) { while (n > 0) { ++it; --n; } while (n < 0) { --it; ++n; } return it; }\n"
    "template <typename It> It prev(It it, long long n = 1) { while (n > 0) { --it; --n; } while (n < 0) { ++it; ++n; } return it; }\n"
    "}\n"
    "#endif\n";

typedef struct {
    const char *header;
    const char *guard;
    const char *source;
} CfPrelude;

static const char cf_prelude_memory[] =
    "#ifndef __CF_PRELUDE_MEMORY\n"
    "#define __CF_PRELUDE_MEMORY 1\n"
    "namespace std {\n"
    "enum memory_order { memory_order_relaxed, memory_order_consume, memory_order_acquire, memory_order_release, memory_order_acq_rel, memory_order_seq_cst };\n"
    "template <typename T> struct allocator {\n"
    "  typedef T value_type;\n"
    "  allocator() noexcept {}\n"
    "  template <typename U> allocator(const allocator<U> &) noexcept {}\n"
    "  T *allocate(unsigned long) { return (T *)0; }\n"
    "  void deallocate(T *, unsigned long) {}\n"
    "};\n"
    "template <typename A> struct allocator_traits {\n"
    "  static unsigned long max_size(const A &) noexcept { return 18446744073709551615UL; }\n"
    "};\n"
    "}\n"
    "#endif\n";

/* std::thread runs its callable synchronously at construction (no real
 * threads in this compiler yet); join/detach are no-ops.  Observable
 * behaviour matches for programs that join before observing results. */
static const char cf_prelude_thread[] =
    "#ifndef __CF_PRELUDE_THREAD\n"
    "#define __CF_PRELUDE_THREAD 1\n"
    "namespace std {\n"
    "struct thread {\n"
    "  thread() {}\n"
    "  template <typename F> thread(F &f) { f(); }\n"
    "  void join() {}\n"
    "  void detach() {}\n"
    "  bool joinable() { return false; }\n"
    "};\n"
    "inline unsigned long hardware_concurrency() { return 1; }\n"
    "}\n"
    "#endif\n";

static const char cf_prelude_mutex[] =
    "#ifndef __CF_PRELUDE_MUTEX\n"
    "#define __CF_PRELUDE_MUTEX 1\n"
    "namespace std {\n"
    "struct mutex {\n"
    "  mutex() {}\n"
    "  void lock() {}\n"
    "  void unlock() {}\n"
    "  bool try_lock() { return true; }\n"
    "};\n"
    "struct timed_mutex {\n"
    "  timed_mutex() {}\n"
    "  void lock() {}\n"
    "  void unlock() {}\n"
    "  bool try_lock() { return true; }\n"
    "  template <typename R> bool try_lock_for(R) { return false; }\n"
    "  template <typename P> bool try_lock_until(P) { return false; }\n"
    "};\n"
    "template <typename M> struct lock_guard {\n"
    "  M *m;\n"
    "  lock_guard(M &mm) : m(&mm) { m->lock(); }\n"
    "  ~lock_guard() { m->unlock(); }\n"
    "};\n"
    "template <typename M> struct unique_lock {\n"
    "  M *m;\n"
    "  bool own;\n"
    "  unique_lock() : m(0), own(false) {}\n"
    "  unique_lock(M &mm) : m(&mm), own(true) { m->lock(); }\n"
    "  unique_lock(unique_lock &o) : m(o.m), own(o.own) { o.m = 0; o.own = false; }\n"
    "  unique_lock &operator=(unique_lock &o) {\n"
    "    if (this != &o) {\n"
    "      if (own) m->unlock();\n"
    "      m = o.m; own = o.own; o.m = 0; o.own = false;\n"
    "    }\n"
    "    return *this;\n"
    "  }\n"
    "  ~unique_lock() { if (own) m->unlock(); }\n"
    "  M *mutex() { return m; }\n"
    "  void lock() { m->lock(); own = true; }\n"
    "  void unlock() { if (own) { m->unlock(); own = false; } }\n"
    "  bool owns_lock() { return own; }\n"
    "};\n"
    "struct once_flag { int done; once_flag() : done(0) {} };\n"
    "template <typename F> void call_once(once_flag &flag, F &f) {\n"
    "  if (!flag.done) { flag.done = 1; f(); }\n"
    "}\n"
    "}\n"
    "#endif\n";

static const char cf_prelude_cerrno[] =
    "#ifndef __CF_PRELUDE_CERRNO\n"
    "#define __CF_PRELUDE_CERRNO 1\n"
    "extern \"C\" int *__errno_location(void);\n"
    "#define errno (*__errno_location())\n"
    "#define ERANGE 34\n"
    "#define EDOM 33\n"
    "#define EINVAL 22\n"
    "#define EPERM 1\n"
    "#define ENOENT 2\n"
    "#define EINTR 4\n"
    "#define EIO 5\n"
    "#define EAGAIN 11\n"
    "#define ENOMEM 12\n"
    "#define EACCES 13\n"
    "#define EFAULT 14\n"
    "#define EBUSY 16\n"
    "#define EEXIST 17\n"
    "#define ENODEV 19\n"
    "#define ENOTDIR 20\n"
    "#define EISDIR 21\n"
    "#define EPIPE 32\n"
    "#endif\n";

static const char cf_prelude_stdexcept[] =
    "#ifndef __CF_PRELUDE_STDEXCEPT\n"
    "#define __CF_PRELUDE_STDEXCEPT 1\n"
    "namespace std {\n"
    "struct exception {\n"
    "  const char *what_str;\n"
    "  exception() : what_str(0) {}\n"
    "  const char *what() const { return what_str; }\n"
    "};\n"
    "struct logic_error : exception { logic_error() {} logic_error(const char *s) { what_str = s; } };\n"
    "struct runtime_error : exception { runtime_error() {} runtime_error(const char *s) { what_str = s; } };\n"
    "struct invalid_argument : logic_error { invalid_argument() {} invalid_argument(const char *s) { what_str = s; } };\n"
    "struct out_of_range : logic_error { out_of_range() {} out_of_range(const char *s) { what_str = s; } };\n"
    "struct domain_error : logic_error { domain_error() {} domain_error(const char *s) { what_str = s; } };\n"
    "struct overflow_error : runtime_error { overflow_error() {} overflow_error(const char *s) { what_str = s; } };\n"
    "struct underflow_error : runtime_error { underflow_error() {} underflow_error(const char *s) { what_str = s; } };\n"
    "}\n"
    "#endif\n";

static const char cf_prelude_locale[] =
    "#ifndef __CF_PRELUDE_LOCALE\n"
    "#define __CF_PRELUDE_LOCALE 1\n"
    "namespace std {\n"
    "struct messages_base { typedef int catalog; };\n"
    "struct mbstate_t { unsigned long long v_; };\n"
    "}\n"
    "#endif\n";

static const char cf_prelude_system_error[] =
    "#ifndef __CF_PRELUDE_SYSTEM_ERROR\n"
    "#define __CF_PRELUDE_SYSTEM_ERROR 1\n"
    "namespace std {\n"
    "class error_category {\n"
    "public:\n"
    "  virtual ~error_category() {}\n"
    "  virtual const char *name() const noexcept { return \"\"; }\n"
    "  virtual string message(int) const { return string(); }\n"
    "  bool operator==(const error_category &o) const { return this == &o; }\n"
    "  bool operator!=(const error_category &o) const { return this != &o; }\n"
    "};\n"
    "struct error_code {\n"
    "  int ev;\n"
    "  const error_category *cat;\n"
    "  error_code() : ev(0), cat(0) {}\n"
    "  error_code(int e, const error_category &c) : ev(e), cat(&c) {}\n"
    "  const string &message() const;\n"
    "};\n"
    "}\n"
    "#endif\n";

static const CfPrelude cf_preludes[] = {
    {"cstdlib", "__CF_PRELUDE_CSTDLIB", cf_prelude_cstdlib},
    {"cstdio", "__CF_PRELUDE_CSTDIO", cf_prelude_cstdio},
    {"utility", "__CF_PRELUDE_UTILITY", cf_prelude_utility},
    {"algorithm", "__CF_PRELUDE_ALGORITHM", cf_prelude_algorithm},
    {"numeric", "__CF_PRELUDE_NUMERIC", cf_prelude_numeric},
    {"iterator", "__CF_PRELUDE_ITERATOR", cf_prelude_iterator},
    {"functional", "__CF_PRELUDE_FUNCTIONAL", cf_prelude_functional},
    {"type_traits", "__CF_PRELUDE_TYPE_TRAITS", cf_prelude_type_traits},
    {"stdarg.h", "__CF_PRELUDE_STDARG", cf_prelude_stdarg},
    {"cstdarg", "__CF_PRELUDE_STDARG", cf_prelude_stdarg},
    {"memory", "__CF_PRELUDE_MEMORY", cf_prelude_memory},
    {"thread", "__CF_PRELUDE_THREAD", cf_prelude_thread},
    {"mutex", "__CF_PRELUDE_MUTEX", cf_prelude_mutex},
    {"cerrno", "__CF_PRELUDE_CERRNO", cf_prelude_cerrno},
    {"stdexcept", "__CF_PRELUDE_STDEXCEPT", cf_prelude_stdexcept},
    {"locale", "__CF_PRELUDE_LOCALE", cf_prelude_locale},
    {"system_error", "__CF_PRELUDE_SYSTEM_ERROR", cf_prelude_system_error},
    {"errno.h", "__CF_PRELUDE_CERRNO", cf_prelude_cerrno},
    {NULL, NULL, NULL}
};

#endif
