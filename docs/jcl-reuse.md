# Reusing the Java Class Library from CFabric

Status: **analysis only** — nothing in this document is implemented. It records
why the native Java frontend cannot host the JCL, what `--jvm` already borrows
from it, and what "reuse rt.jar" would actually cost.

Related: [Java source guide](micro-java.md), [JVM target](jvm-target.md).

---

## The direction of the bridge matters

The JCL is Java code. There are only two ways to execute it: run a JVM, or
translate it to something else ahead of time. Neither is a foreign-function
problem, and the Foreign Function & Memory API does not help here.

| API | Direction | Can it reach the JCL? |
| --- | --- | --- |
| `java.lang.foreign` (JEP 454, final in JDK 22) | Java → native | **No.** It calls C symbols from a running JVM. |
| JNI invocation API (`JNI_CreateJavaVM`) | native → Java | Yes, by starting a JVM and talking to it as a library. |
| AOT translation of `.class` files | Java → native | Yes, by reimplementing the JVM semantics the classes assume. |

FFM is still valuable, but in the other direction: generated Java can call
arbitrary C libraries while keeping `java.util.*`, `java.time` and `java.nio`.
That is the combination worth having, and it needs no new native layer.

---

## What the native frontend currently models

`src/micro/micro_java.c` (1335 lines) translates MicroJava to C, then to the
netlist/IR. The value model is deliberately not Java's:

| Java | cfabric native lowering | Anchor |
| --- | --- | --- |
| `String` | `const char *`, NUL-terminated bytes | `ctype()`, `micro_java.c:238-245` |
| object | one flat `JObject { int tag; ... }` struct | `emit_runtime()`, ~`micro_java.c:1089` |
| exception | `static int je; static const char *jmessage;` | `emit_runtime()` |
| allocation | bump arena `jalloc`/`jfree`, released at exit | `emit_heap()` |
| array | `JArray *` plus a private runtime | `micro_java_arrays.inc` |

No GC, no object identity contract, no `hashCode`/`equals`, no UTF-16 strings.
Every one of those is a JCL prerequisite, so "call the JCL from here" is not a
missing helper function — it is a different runtime.

### Why the FFM support does not close the gap

`src/micro/micro_java_ffm.inc` accepts a statically resolvable subset and emits
a **direct C call**. It is a syntax mapping, not a linker:

- 11 symbols: `abs`, `llabs`, `toupper`, `tolower`, `puts`, `strlen`, `strcmp`,
  `sqrt`, `sin`, `cos`, `pow`
- 4 layouts: `JAVA_INT`, `JAVA_LONG`, `JAVA_DOUBLE`, `ADDRESS`
- no structs, no callbacks, no writable memory, no variadic calls

`java.lang.String` is not a C symbol, so no amount of whitelist growth reaches
the JCL through this path. Any change here should be described as "supported C
symbols", not as general FFM.

---

## What `--jvm` already borrows from the JCL

The JVM backend (`src/arch/jvm_classfile.c`, 5615 lines) emits classfile v52
with a verifier-derived `StackMapTable`, and the emitted class calls real JCL
types through a libc shim. Verified against OpenJDK 27:

```sh
cfabric --jvm Hello.java -o Hello.class   # class is always named CFProgram
mv Hello.class CFProgram.class
java -cp . CFProgram                      # result=Hello World
javap -p -c CFProgram.class | grep -o 'java/[a-zA-Z/]*' | sort -u
```

That lists `java/lang/Object`, `java/lang/System`, `java/io/PrintStream`,
`java/lang/String`, `java/lang/StringBuilder`, `java/lang/Math`,
`java/lang/Long`, `java/lang/Double`, `java/lang/Float`,
`java/nio/charset/Charset`, plus the project's own `java/util/Base` helper.

So the JCL is already in use on this path — as a *host*, with C semantics
lowered on top of it. That distinction is the whole design space:

- **host the JCL** (run on a JVM): free, complete, no native work
- **reuse the JCL** (link it into a native binary): a VM, not a bridge
- **replace the JCL** (grow a mini-JCL): cost is per-API, forever

---

## Options for reusing an existing JCL

| # | Option | What is reused | Work | Verdict |
| --- | --- | --- | --- | --- |
| 1 | Lower MicroJava to the stack IR and run under `--jvm` | the real JCL, in full | frontend value-model work, no native code | **recommended** |
| 2 | JNI invocation API from generated C | a real JCL at run time, as a linked library | ~6 JNI calls, plus `dlopen` of `libjvm` | good for isolated calls |
| 3 | rt.jar as a compile-time API index | signatures, hierarchy, descriptors | a v52 reader | useful, not sufficient alone |
| 4 | AOT-translate rt.jar to native | the class bodies | a JVM: loaders, GC, reflection, monitors, intrinsics | research project |
| 5 | Vendor a permissively licensed JCL | Harmony / libcore sources | a full Java frontend first | blocked on the frontend |
| 6 | Grow a mini-JCL in `src/micro` | nothing | one API at a time | steady cost, no ceiling |

### 1. Host: run on a JVM

The JCL comes for free; the frontend has to stop being a C dialect. Concretely:

- lower the MicroJava AST to the typed stack IR instead of emitting C
- `J_STRING` → real `java.lang.String`, `JObject` → real classes, `JArray` →
  real arrays, `je`/`jmessage` → `athrow` and `Throwable`
- pick the entry-class name (currently hardcoded `CFProgram`) and allow several
  classes per file
- keep generics/boxing/collections as frontend gaps; the JCL is still reachable
  from generated bytecode as soon as the descriptors line up

### 2. Reuse: JNI invocation

Minimum native surface, if JCL calls from native code are really wanted:

- `dlopen("libjvm")`, `dlsym` → `JNI_CreateJavaVM`, `AttachCurrentThread`,
  `DestroyJavaVM`
- `FindClass`, `GetStaticMethodID`, `GetMethodID`, `NewStringUTF`,
  `GetStringUTFChars`, `ReleaseStringUTFChars`
- `PushLocalFrame`/`PopLocalFrame`, `ExceptionCheck`, `ExceptionDescribe`,
  `ExceptionClear`
- `JAVA_HOME` discovery and a classpath (or an exploded `lib/modules` image)

Costs: 50–100 ms startup, tens of MB of RSS, a second GC, and every Java object
is an opaque `jobject` — it can never be a C struct.

### 4. AOT: the reason rt.jar is a trap

The classes inside rt.jar are bytecode. Using them means supplying everything
they assume: `native` methods declared in `java.base`, class loading and
initialization order, `Class`/reflection metadata, `MethodHandle`/`VarHandle`
and `invokedynamic`, `Unsafe`, monitors, `System.arraycopy`,
`Object.getClass`, and a GC with the JCL's own weak/soft/final reference
semantics. The JCL is the least AOT-friendly Java corpus in existence. Options
3 and 4 are worth separating for exactly this reason: indexing rt.jar is cheap,
executing it is a VM.

### 5. Permissive JCL sources

CFabric is MIT (see `LICENSE`). OpenJDK is GPLv2+CE, so vendoring or linking its
class libraries is not MIT-compatible. Apache Harmony and Android's libcore are
Apache-2.0 and would be the practical donors — but both are written in modern
Java (generics, enums, annotations, nested classes, overloads), all of which the
frontend rejects today. That work is frontend work, independent of the JCL.

---

## rt.jar specifics

- Exists in JDK 1.2 through 8. Removed in JDK 9, replaced by `lib/modules`
  (jimage). For a modern JDK use `jimage extract` or `jlink --add-modules
  java.base`.
- Class file level **v52** — the same level `src/arch/jvm_classfile.c` already
  emits, so a reader and the writer would agree on the format.
- Roughly tens of MB and on the order of 20k classes: fine to index, not fine to
  translate casually.
- API ceiling: no modules, no `List.of`, no `java.net.http`, no records, no
  `var`. Fine for a compatibility target, wrong for "the JCL".
- It contains no native code. Every `native` method is an obligation for the
  embedder.
- There is no class-file **reader** in the tree today; `0xCAFEBABE` appears only
  in the writer (`jvm_classfile.c:5518`).

---

## Minimum native APIs, per goal

| Goal | Native surface required |
| --- | --- |
| Native path, today's subset | `malloc`/`memcpy`/`printf` (already via `mb_emit_prelude`) |
| Native path + mini-JCL | the above, plus a GC (or region semantics) and `malloc`-backed strings |
| JNI invocation of a real JCL | `dlopen`/`dlsym` + ~6 JNI calls + `JAVA_HOME` |
| AOT of `java.base` | threads (`pthread`), `mmap`, `clock_gettime`, file and socket syscalls, atomics, `dlopen` if FFM is kept, and a GC |
| `--jvm` host | none — the JDK supplies all of it |

The last row is the point: the only option with zero native obligations is the
one that already works.

---

## Recommendation

1. Treat "JCL support" as **routing to the JVM backend**, not as an FFI feature.
   That is a frontend milestone, and it is testable against `javac`.
2. Do not build a JNI bridge to obtain the JCL. It buys a second runtime and an
   opaque object model for calls that option 1 makes native.
3. If a class-file reader appears, scope it to **indexing** (`--jvm`-adjacent
   tooling, signature checks, disassembly). Use it on `lib/modules` via
   `jimage`, not on rt.jar, unless JDK 8 compatibility is an explicit goal.
4. Keep `micro_java_ffm.inc` honest: it is a C-symbol whitelist. FFM's real
   payoff on this project is generated Java calling arbitrary C, which option 1
   makes available immediately.

## Open questions

- Should `--jvm` accept `.java` input directly? It does today only by going
  through C, and the class is always named `CFProgram`.
- Is JDK 8 / v52 a supported compatibility target, or is v52 just what the
  emitter happened to produce?
- Would a mini-JCL (`String`, `StringBuilder`, `Math`, boxing) be worth its cost
  once option 1 exists?
