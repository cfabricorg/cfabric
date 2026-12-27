# Fabric (`.fab`) Current Syntax Reference

This document describes the syntax implemented in the [Fab lexer](../src/frontend/fab/fab_lexer.c) and [lowering pass](../src/frontend/fab/fab_synth.c). See [examples/fab](../examples/fab/) for runnable programs.

---

## 1. Comments & Blocks
- **Line comments:** `# ...` or `// ...`
- **Indentation:** Blocks after `:` or `=` are indentation-based (no `{ }` braces or semicolons).

---

## 2. Types
| Fabric | C-ABI Equivalent |
|---|---|
| `int` | `int64_t` (default for unannotated params) |
| `float` | `double` |
| `str`, `cstr` | `const char *` |
| `bool` | `bool` |
| `void` | `void` |
| `i8`, `i16`, `i32`, `i64` | `int8_t`..`int64_t` |
| `u8`, `u16`, `u32`, `u64` | `uint8_t`..`uint64_t` |
| `f32`, `f64` | `float`, `double` |
| `*T` | `T * restrict` |
| `[T]` | List struct `{ T *data; int64_t len; }` |
| `T?` | Optional struct `{ bool has_val; T val; }` |
| `Result[T]` / `Result[T, E]` | Result struct `{ bool is_ok; T ok_val; E err_val; }` |

---

## 3. Functions & Built-ins
- **Expression-bodied:**
  ```fab
  add_mul(a, b, c) = a * b + c
  is_even(x: int) -> bool = x % 2 == 0
  ```
- **Block-bodied & default arguments:**
  ```fab
  print_primes(count: int, start: int = 2):
      ...
  ```
- **External C-ABI:**
  ```fab
  extern puts(s: cstr) -> i32
  ```
- **Built-in helpers:** `printf(...)`, `print(msg)`, `print_inline(msg)`.

---

## 4. Variables & Operators
- **Type-inferred local:** `x := 10`
- **Explicitly typed local:** `e: ParseError = EmptyInput`
- **List destructuring:** `[a, _, c] := [10, 20, 32]`
- **Operators:** `+`, `-`, `*`, `/`, `%`, `++`, `--`, `+=`, `-=`, `*=`, `/=`, `==`, `!=`, `<`, `<=`, `>`, `>=`, `!`, `not`, `and`, `or`, `bitor`.

---

## 5. Control Flow & Loops
- **`if` with optional `else`**
  ```fab
  if x > 0:
      return 1
  else:
      return 0
  ```
- **`for` ranges (`..<` or `..` exclusive, `..=` inclusive):**
  ```fab
  for i in 1..=5
      if i == 3:
          skip
  ```
- **`while` / `break` / `skip` / `return`:**
  ```fab
  while d * d <= n:
      if n % d == 0:
          return false
      d++
  ```

---

## 6. Structs, Methods, Enums, `Result`, and `when`
- **Struct constructors and `with`:**
  ```fab
  struct Point
      x: int
      y: int

  p1: Point = Point(3, 0)
  p2: Point = p1 with (x: 10)
  ```
- **Struct methods** declare their ordinary parameters inside the struct and access the receiver through `self`.
  ```fab
  struct Counter
      value: int

      add(amount: int = 1):
          self.value += amount

      doubled() -> int = self.value * 2

  main():
      counter: Counter = Counter(20)
      counter.add()
      return counter.doubled() - 42
  ```
  A method on a variable or a field can update the original struct through `self`. Calls on constructor results and other temporary values use a temporary receiver.
- **Receiver-first calls** allow `code.evaluate()` as shorthand for `evaluate(code)` when the free function is already defined and takes a first argument. A field takes priority over dot-call lookup. If `entry.size` is a field, access it as `entry.size` and call a same-named free function as `size(entry)`. Calling the field as `entry.size()` is an error.
- **`enum` (unit & payload variants):**
  ```fab
  enum ParseError
      EmptyInput
      NegativePoints(value: int)
  ```
- **`Result[int]` & `when`:**
  ```fab
  when r
      ok(v) -> return v
      err(_) -> return 1
  ```

---

## 7. Indexed sums, lists and pipelines

A typed local can sum an expression over one or more dimensions.

```fab
dot(a: *f32, b: *f32, n: i64) -> f32:
    value: f32 = sum(i in n, a[i] * b[i])
    return value

tap(x: *f32, w: *f32, stride: i64) -> f32:
    value: f32 = sum(i in 3, j in 3, x[i * stride + j] * w[i * 3 + j])
    return value
```

Each index ranges over `0..<extent` and is local to the sum. The leftmost
index is outermost. An extent is a nonnegative integer literal or an i32/i64
binding. A nonpositive extent gives zero. Indices must be fresh. The destination
cannot appear inside its own initializer. Use the complete initializer with
an explicit f32, f64, i32 or i64 accumulator. Ordinary calls to functions
named `sum` and pipeline sums retain their meanings.

This form lowers to counted loops with a zero-initialized accumulator and
`+=` on each term. It inherits the compiler's ordinary loop optimizations,
including possible floating-point reassociation and FMA. It does not check
raw pointer lengths. Use separate input validation for externally supplied
buffers.
- **List literals:** `nums: [int] = [1, 2, 3, 4]` (`nums.len`, `nums.data[i]`)
- **Range & list pipelines (`keep where`, `map`, `sum`, `count`):**
  ```fab
  0..<n | keep where it % 2 == 0 | sum

  nums
  | keep where is_even(it)
  | map(it * 2)
  | sum
  ```

---

## 8. Modules, `defer`, `comptime`, & Inline Tests
- **Modules (`pub` & `use`):**
  ```fab
  use math_mod.ops (add_one as inc)
  ```
- **Scope-exit cleanup (`defer`):**
  ```fab
  defer free(buf)
  ```
- **Compile-time evaluation (`comptime`):**
  ```fab
  x := comptime 20 + 22
  ```
- **Forth-style stacks (`stack[int]`):**
  ```fab
  s: stack[int] = stack()
  s | push(10) | push(20) | swap | dup
  ```
- **Inline `test` & `assert`:**
  ```fab
  test "is_even works"
      assert is_even(4)
      assert not is_even(3)
  ```

---

## 9. Complete Runnable Example

```fab
extern malloc(sz: u64) -> *u8
extern free(p: *u8)

is_even(x: int) -> bool = x % 2 == 0

even_sum(n: int = 10) -> int =
    0..n
    | keep where is_even(it)
    | sum

main():
    base := comptime 20 + 22
    buf := malloc(64)
    defer free(buf)

    s: stack[int] = stack()
    s | push(base) | push(even_sum()) | swap | dup

    printf("stack len=%lld top=%lld next=%lld\n", s.len, s.data[2], s.data[1])
    return 0
```
