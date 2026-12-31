<p align="center">
  <img width="541" src="docs/logo.svg" alt="brotli-cpp: brotli for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-84cc16?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/brotli-1.2.1-fcd34d?style=flat-square" alt="brotli 1.2.1">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 20 lines in C, 4 with brotli-cpp">

**The brotli you know, without the pain of C.**

A small C++17/C++23 wrapper for [brotli](https://github.com/google/brotli) 1.2.1, the C library for lossless compression (RFC 7932, `Content-Encoding: br` in browsers).

- **Easy:** one line to pack, one line to unpack.
- **Safe:** brotli states free themselves, and a size limit protects you from zip bombs.
- **Clear:** errors are values (`std::expected`), or exceptions with `brotli::orThrow`.
- **Small:** one header, C++17 or C++23.
- **Tested:** 1277218 cases compared with the C library.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(brotli-cpp)
target_link_libraries(my_app PRIVATE brotli_cpp::brotli_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(brotli_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE brotli_cpp::brotli_cpp)
```

The install puts the brotli headers and the two C++17 headers in the subfolder `brotli_cpp`, and the C library has its own name (`brotli_cpp_c`), so nothing overwrites the files of a system brotli.

</details>

### Step 2. Use it

```cpp
#include <brotli.hpp>
#include <cstdio>
#include <string>

int main()
{
    const std::string data(10000, 'x');

    auto packed = brotli::compress(data, {5}); // quality 5; the default 11 packs best, but very slowly
    if (!packed) {
        std::fprintf(stderr, "compress: %s\n", packed.error().message.c_str());
        return 1;
    }
    auto back = brotli::decompress(*packed, 1 << 20); // at most 1 MiB of output: protects from a zip bomb
    if (!back) {
        std::fprintf(stderr, "decompress: %s\n", back.error().message.c_str());
        return 1;
    }
    std::printf("%zu -> %zu -> %zu bytes\n", data.size(), packed->size(), back->size());
}
```

In parts, when the data is not all in memory, here with exceptions (`brotli::orThrow` throws `std::system_error`):

```cpp
auto c = brotli::orThrow(brotli::Compressor::create({5}));
std::vector<std::uint8_t> out, buf(64 * 1024);
for (brotli::Input rest = data;;) { // Finish: `data` is the last part; give the earlier ones in the same way with Process
    const brotli::Step s = brotli::orThrow(c.compress(rest, buf, brotli::Operation::Finish));
    out.insert(out.end(), buf.begin(), buf.begin() + s.written);
    rest = rest.subspan(s.read);
    if (s.done) // the stream is ready
        break;
}

auto d = brotli::orThrow(brotli::Decompressor::create());
std::vector<std::uint8_t> back;
for (brotli::Input rest = out;;) {
    const brotli::Step s = brotli::orThrow(d.decompress(rest, buf));
    back.insert(back.end(), buf.begin(), buf.begin() + s.written);
    rest = rest.subspan(s.read);
    if (s.done || (s.read == 0 && s.written == 0)) // the end of the stream or the end of the data
        break;
}
brotli::orThrow(d.finish()); // throws when the data was cut
```

## 📖 API

| Call | What it does |
|---|---|
| `brotli::compress(src, options = {})` | Compresses all of `src` into one stream (the same as `BrotliEncoderCompress`) and returns `brotli::Bytes`. |
| `brotli::decompress(src, maxSize, largeWindow = false)` | Unpacks one stream and returns `brotli::Bytes`. A result longer than `maxSize`, cut data and anything after the end of the stream are errors. |
| `brotli::Compressor::create(options = {})` | Creates a compressor for data in parts (`BrotliEncoderCreateInstance`). |
| `Compressor::compress(in, out, op)` | One call of `BrotliEncoderCompressStream`; `op` is `brotli::Operation::Process`, `Flush` or `Finish`. |
| `brotli::Decompressor::create(largeWindow = false)` | Creates a decompressor for data in parts (`BrotliDecoderCreateInstance`). |
| `Decompressor::decompress(in, out)` | One call of `BrotliDecoderDecompressStream`. |
| `Decompressor::finish()` | Call it when the input has ended: an error if the stream did not reach its end. |
| `brotli::Options` | `quality` (0-11, default 11), `windowBits` (10-24, default 22), `mode` (`Mode::Generic`, `Text`, `Font`), `largeWindow` (default `false`). |
| `brotli::Step` | The result of one call with a part of the data: `read` (how many bytes were taken from the start of `in`), `written` (how many were written at the start of `out`), `done`. |
| `brotli::Bytes` | `std::vector<std::uint8_t>` |
| `brotli::Result<T>` | `brotli::expected<T, brotli::Error>` |
| `brotli::expected`, `brotli::span` | `std::expected` and `std::span` when the standard library has them (C++23, C++20); in C++17 `tl::expected` and `nonstd::span` (span-lite) with almost the same interface. |
| `brotli::orThrow(result)` | Returns the value or throws `std::system_error` with the same code. |

<details>
<summary><b>Good to know: quality, windows, streams, after an error</b></summary>
<br>

- `src`, `in` (`brotli::Input`) can be any `std::string`, `std::string_view`, string literal, or a `std::vector`, `std::array` or `span` of bytes, without a cast; `brotli::asText(bytes)` shows the result as text (`std::string_view`). `out` is a `brotli::span<std::uint8_t>`.
- **Options:** `{5}` sets only the quality, `{5, 18}` also the window; in C++20 you can write `{.quality = 5, .windowBits = 18}`.
- **Quality 11 is very slow.** On one core (GCC -O2, artificial text) the results were: quality 1 about 300 MB/s, 5 about 40 MB/s, 9 about 20 MB/s, 11 below 1 MB/s. The default is 11, as in C: good for files that you pack once. To compress live data, set about 5.
- `windowBits` says how far back brotli looks for repeated data: 2^`windowBits` bytes. `Mode::Text` changes nothing in brotli 1.2.1.
- **`largeWindow`** allows `windowBits` up to 30 (from quality 3). A stream with a window over 24 bits is no longer standard brotli: browsers reject it, and `decompress` and `Decompressor` also need `largeWindow = true`. The compressor then takes more than 2^(`windowBits` + 1) bytes of memory, and the decompressor up to 1 GiB instead of 16 MiB. In a 32-bit program, quality 10 and 11 with `windowBits` 29 and 30 is always `not_enough_memory`.
- Repeat a call with the rest of `in` (`in.subspan(step.read)`) and the same `op` until `done`:
  - `Process`: all of `in` is read. brotli decides itself when to write something.
  - `Flush`: everything that went in so far can be read.
  - `Finish`: the stream is ready. For the next one create a new `Compressor`.
  - Unpacking: `done` is the end of the stream, and all of it is written. Bytes after it stay unread in `in`.
- `Compressor` and `Decompressor` free the brotli state themselves. You can move them, but you cannot copy them.
- **After an error:** damaged data and no memory are permanent, every later call returns the same error. After `operation_not_permitted` and `trailing_data` nothing is lost: you can go on without this data.

</details>

## 🚨 Errors

`result.error()` is `brotli::Error { std::error_code code; std::string message; }`. In C the decoder has its own codes (`BrotliDecoderErrorCode`): `code` then has the category `brotli::category()` with the name `"brotli"`. Compare it with `brotli::errc`, which has the names from C without `BROTLI_DECODER_` and `ERROR_`. `message` is the text from `BrotliDecoderErrorString`. The encoder in C only says "no", so its errors are `std::errc`.

| Code | When |
|---|---|
| `std::errc::bad_message` | a common condition for bad data: every `FORMAT_*`, `NEEDS_MORE_INPUT` and `trailing_data` is equal to it |
| `brotli::errc::NEEDS_MORE_INPUT` | the data was cut (also an empty `src`) |
| `brotli::errc::trailing_data` | there is something after the end of the stream |
| `brotli::errc::FORMAT_*` | the data is damaged or is not brotli; 17 codes from C say what is wrong |
| `brotli::errc::NEEDS_MORE_OUTPUT` | the result of `decompress` is longer than `maxSize`; `finish()`: not all of the result was taken |
| `std::errc::not_enough_memory` | brotli did not get memory; the decoder codes `ALLOC_*` are also equal to it |
| `std::errc::invalid_argument` | an option out of range or an object after a move |
| `std::errc::operation_not_permitted` | new data after `Finish` or during an unfinished `Flush` |

brotli has no checksum. So damaged data can unpack to wrong bytes without any error.

## 🔍 Differences from the C API

The wrapper returns exactly the same as the C API. The test checks this mostly on bad data: in 1277218 cases (153890 of them end with an error) it compares the error code, the counters and every byte of the result. It uses data cut in every place, every byte damaged, 3000 random damages, foreign data, a `maxSize` limit that is exact and too small by one, input and output byte by byte, and random sequences of calls. The differences are there on purpose:

<details>
<summary><b>Show all 5 differences</b></summary>
<br>

1. **Options out of range are the error** `invalid_argument`. C silently takes the nearest value, at quality 0-2 it silently gives up the large window, and with a window over 24 bits it silently writes a stream that a normal decoder cannot read.
2. **No memory in the encoder is the error** `not_enough_memory`. brotli built in the default way then ends the whole program (`exit(1)`). Our CMake turns this off, but then after a failed allocation C can report success and give a correct, empty stream instead of the data, and with more than 3 MB of data free the same memory twice. So the wrapper gives the encoder its own allocator: after the first failure it always refuses, and the result is rejected. In a 32-bit program, quality 10-11 with `windowBits` 29-30 always ends the same way: the C array would have 4 GiB or more, its size wraps around to zero, and C writes to `NULL`. C can handle up to 256 KiB given at one time; the wrapper refuses then too.
3. **Data after the end of the stream is the error** `trailing_data`. `BrotliDecoderDecompress` skips it, and `BrotliDecoderDecompressStream` reports success again and again and does not read it, so a simple loop never ends.
4. **`decompress` says what is wrong.** `BrotliDecoderDecompress` returns only "error", the same for damaged data, cut data and a too small buffer.
5. **An object after a move** returns `invalid_argument`. C would read from `NULL`.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer and a compiler with C++17 or newer. CMake downloads brotli with FetchContent (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds one static library from its source, without tools and tests. The CMake project of brotli itself is not used, because it does not export targets for `find_package`. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer brotli release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- Not supported: dictionaries, metadata blocks, your own allocators, the other parameters of the encoder (block size, NPOSTFIX, NDIRECT) and a `std::streambuf` adapter.
- `decompress` reads exactly one stream. Read several joined ones with `Decompressor`, a new one for each stream.
- `brotli::Bytes` is a normal `std::vector`: when there is no memory for the result, it throws `std::bad_alloc`.

## 📄 License

brotli uses the MIT license (file `LICENSE` in the brotli source) and is linked statically here. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
