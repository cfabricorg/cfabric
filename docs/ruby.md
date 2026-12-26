# Native Ruby frontend

CFabric compiles an experimental subset of Ruby directly to its netlist IR.
The default Make build includes it. For a smaller compiler, use
`make FRONTENDS=ruby cfabric`. The compiler and its output work without
a Ruby installation.

```sh
./cfabric --lang=ruby -e 'puts 42'
./cfabric examples/ruby/squares.rb
./cfabric -o squares examples/ruby/squares.rb
./squares
./cfabric -c -o squares.o examples/ruby/squares.rb
cc squares.o -o linked
./linked
make test-ruby
```

All three ways to run [squares.rb](../examples/ruby/squares.rb) print
`Result: 55`. The script starts at the top level. Defining a method named
`main` does not invoke it.

```ruby
def square(n)
  n * n
end

sum = 0
[1, 2, 3, 4, 5].each do |n|
  sum += square(n)
end

puts "Result: #{sum}"
```

[Counter](../examples/ruby/counter.rb) uses an instance, a hash, and a
range. [Fibonacci](../examples/ruby/fib.rb) combines recursion and `map`.

## Supported subset

- Methods with up to four positional parameters, implicit and explicit
  returns, and recursion with a base return before the recursive call. Use
  parentheses for ambiguous calls and for method arguments after a dot.
- Signed 64-bit integers, doubles, `true`, `false`, `nil`, comparisons,
  arithmetic, integer bitwise operations, and powers with nonnegative
  literal integer exponents. Integer division rounds down and the remainder
  takes the sign of the divisor.
- `if`, `elsif`, `else`, `unless`, statement modifiers, ternary expressions,
  `while`, `until`, `break`, and `next`. Only `false` and `nil` are falsey.
- Single- and double-quoted strings, interpolation, concatenation, `to_s`,
  `puts`, and `print`. Strings use NUL-terminated bytes. Length counts bytes.
- Fixed-length homogeneous arrays with negative indexing, element updates,
  `size`, `length`, `empty?`, `sum`, and `join`. Hash literals accept a fixed
  set of literal symbol or string keys. Existing entries can be updated.
- `each` and `map` on arrays and integer ranges, and `times` on integers.
  Both `do ... end` and `{ ... }` blocks can update outer variables. A block
  parameter shadows the outer binding. Use a range directly as the receiver,
  e.g. `(1..5).map { |i| i * i }`. Range `each` works as a statement.
- Classes with `new`, `initialize`, instance variables, and statically resolved
  instance methods. Initialize every field with an unconditional assignment
  in `initialize`. Instances and arrays preserve reference identity.

## Compilation and limits

The [frontend](../src/frontend/ruby/) parses the script once, discovers
reachable methods by argument type, and emits a native function per
specialization. For example, calls to `square(2)` and `square(2.5)` use
separate integer and floating-point code. Iterator blocks become loops in
the caller. The compiler checks the syntax of unused methods but only
checks their types when a call reaches them.

Each local, field, array element type and method result must keep a single
type within a specialization. Conditional expressions and short-circuit
operations must have compatible result types. Define locals before a branch
or loop if later statements need them. Integer arithmetic has no arbitrary
precision promotion. Float formatting uses up to 15 significant digits.

Heap storage for arrays, objects and temporary strings is reclaimed when
the script exits. Long loops that allocate on each iteration can therefore
use substantial memory. A failed runtime check, such as an out-of-bounds
array access or integer division by zero, prints a diagnostic and returns
status 1. The subset has no Ruby exception handling, general closures,
`yield`, dynamic dispatch, inheritance, modules, `require`, gems or standard
library loading.

## Packages and embedding

Create a script package with `./cfpkg new --lang ruby demo`. The compiler
recognizes `.rb`, `--lang=ruby`, and `--lang=rb`.

Embedders can call `cf_compile_ruby(source)` and retrieve the script entry
point as `int (*)(void)` with `cf_get_fn("main")`. See the
[tests](../tests/frontends/ruby/test_ruby.py) for repeated calls and error
recovery. Tests use saved expectations and also compare output with
`ruby` when it is on the path.

## Performance

Use `make bench-ruby` to compare fresh processes and warm execution with
the local Ruby interpreter and YJIT when available. The [benchmark
guide](../bench/ruby/README.md) includes sample results and the exact
timing boundaries.
