#pragma once
// C++17/C++23 RAII wrapper for brotli 1.2.1: one-shot compress/decompress to std::vector and streaming
// Compressor/Decompressor. Errors carry brotli's BrotliDecoderErrorCode (brotli::errc) or, for the encoder,
// which has no codes of its own, a std::errc.

#include <brotli/decode.h>
#include <brotli/encode.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace brotli {

// Everything up to the C++17/C++23 switch below is shared by both variants: one category object, so error
// codes compare equal in a program that mixes both standards.

// The BrotliDecoderErrorCode values of brotli/decode.h under their C names, without BROTLI_DECODER_ and ERROR_:
// e.code == brotli::errc::NEEDS_MORE_INPUT. FORMAT_* is corrupt data: all of them, and data that is cut short or
// followed by something else, also equal std::errc::bad_message. ALLOC_* equal std::errc::not_enough_memory.
enum class errc {
    NEEDS_MORE_INPUT = BROTLI_DECODER_NEEDS_MORE_INPUT,   // the data ends too early
    NEEDS_MORE_OUTPUT = BROTLI_DECODER_NEEDS_MORE_OUTPUT, // the output is over the limit
    trailing_data = 100, // not from C, which ignores what follows the stream
    FORMAT_EXUBERANT_NIBBLE = BROTLI_DECODER_ERROR_FORMAT_EXUBERANT_NIBBLE,
    FORMAT_RESERVED = BROTLI_DECODER_ERROR_FORMAT_RESERVED,
    FORMAT_EXUBERANT_META_NIBBLE = BROTLI_DECODER_ERROR_FORMAT_EXUBERANT_META_NIBBLE,
    FORMAT_SIMPLE_HUFFMAN_ALPHABET = BROTLI_DECODER_ERROR_FORMAT_SIMPLE_HUFFMAN_ALPHABET,
    FORMAT_SIMPLE_HUFFMAN_SAME = BROTLI_DECODER_ERROR_FORMAT_SIMPLE_HUFFMAN_SAME,
    FORMAT_CL_SPACE = BROTLI_DECODER_ERROR_FORMAT_CL_SPACE,
    FORMAT_HUFFMAN_SPACE = BROTLI_DECODER_ERROR_FORMAT_HUFFMAN_SPACE,
    FORMAT_CONTEXT_MAP_REPEAT = BROTLI_DECODER_ERROR_FORMAT_CONTEXT_MAP_REPEAT,
    FORMAT_BLOCK_LENGTH_1 = BROTLI_DECODER_ERROR_FORMAT_BLOCK_LENGTH_1,
    FORMAT_BLOCK_LENGTH_2 = BROTLI_DECODER_ERROR_FORMAT_BLOCK_LENGTH_2,
    FORMAT_TRANSFORM = BROTLI_DECODER_ERROR_FORMAT_TRANSFORM,
    FORMAT_DICTIONARY = BROTLI_DECODER_ERROR_FORMAT_DICTIONARY,
    FORMAT_WINDOW_BITS = BROTLI_DECODER_ERROR_FORMAT_WINDOW_BITS,
    FORMAT_PADDING_1 = BROTLI_DECODER_ERROR_FORMAT_PADDING_1,
    FORMAT_PADDING_2 = BROTLI_DECODER_ERROR_FORMAT_PADDING_2,
    FORMAT_DISTANCE = BROTLI_DECODER_ERROR_FORMAT_DISTANCE,
    FORMAT_BLOCK_SWITCH = BROTLI_DECODER_ERROR_FORMAT_BLOCK_SWITCH,
    COMPOUND_DICTIONARY = BROTLI_DECODER_ERROR_COMPOUND_DICTIONARY,
    DICTIONARY_NOT_SET = BROTLI_DECODER_ERROR_DICTIONARY_NOT_SET,
    INVALID_ARGUMENTS = BROTLI_DECODER_ERROR_INVALID_ARGUMENTS,
    ALLOC_CONTEXT_MODES = BROTLI_DECODER_ERROR_ALLOC_CONTEXT_MODES,
    ALLOC_TREE_GROUPS = BROTLI_DECODER_ERROR_ALLOC_TREE_GROUPS,
    ALLOC_CONTEXT_MAP = BROTLI_DECODER_ERROR_ALLOC_CONTEXT_MAP,
    ALLOC_RING_BUFFER_1 = BROTLI_DECODER_ERROR_ALLOC_RING_BUFFER_1,
    ALLOC_RING_BUFFER_2 = BROTLI_DECODER_ERROR_ALLOC_RING_BUFFER_2,
    ALLOC_BLOCK_TYPE_TREES = BROTLI_DECODER_ERROR_ALLOC_BLOCK_TYPE_TREES,
    UNREACHABLE = BROTLI_DECODER_ERROR_UNREACHABLE,
};

} // namespace brotli

template <>
struct std::is_error_code_enum<brotli::errc> : std::true_type {};

namespace brotli {

// name() "brotli"; message() is BrotliDecoderErrorString()'s text, "ERROR_FORMAT_CL_SPACE", and words for the
// three codes that are no errors in C.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "brotli"; }
        std::string message(int c) const override
        {
            switch (static_cast<errc>(c)) {
            case errc::NEEDS_MORE_INPUT: return "the data ends before the end of the brotli stream";
            case errc::NEEDS_MORE_OUTPUT: return "the decompressed data is over the size limit";
            case errc::trailing_data: return "something follows the end of the brotli stream";
            default: break;
            }
            const char* const text = BrotliDecoderErrorString(static_cast<BrotliDecoderErrorCode>(c));
            return *text == '_' ? text + 1 : text; // C has "_ERROR_FORMAT_CL_SPACE"
        }
        std::error_condition default_error_condition(int c) const noexcept override
        {
            const auto e = static_cast<errc>(c);
            if (e == errc::NEEDS_MORE_INPUT || e == errc::trailing_data ||
                (c <= BROTLI_DECODER_ERROR_FORMAT_EXUBERANT_NIBBLE && c >= BROTLI_DECODER_ERROR_FORMAT_BLOCK_SWITCH))
                return std::errc::bad_message;
            if (c <= BROTLI_DECODER_ERROR_ALLOC_CONTEXT_MODES && c >= BROTLI_DECODER_ERROR_ALLOC_BLOCK_TYPE_TREES)
                return std::errc::not_enough_memory;
            return {c, *this};
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == std::errc::bad_message, e.code == brotli::errc::NEEDS_MORE_OUTPUT
    std::string message;  // code.message(), or what exactly is wrong with the arguments
};

using Bytes = std::vector<std::uint8_t>;

// What the data is. Text changes nothing in brotli 1.2.1.
enum class Mode { Generic = BROTLI_MODE_GENERIC, Text = BROTLI_MODE_TEXT, Font = BROTLI_MODE_FONT };

// Compression settings: compress(data, {5}), or {.quality = 5} in C++20. A value out of range is
// std::errc::invalid_argument; C would silently take the nearest one.
struct Options {
    int quality = BROTLI_DEFAULT_QUALITY;   // 0 fast .. 11 smallest and very slow (the default, as in C)
    int windowBits = BROTLI_DEFAULT_WINDOW; // 10..24: looks for repeats in the last 2^windowBits bytes
    Mode mode = Mode::Generic;
    // Allows windowBits up to 30, for quality 3 and more. A stream over 24 is not standard brotli (RFC 7932):
    // browsers refuse it, and decompress needs largeWindow too. The encoder can take over 2^(windowBits + 1) bytes.
    // In a 32-bit program quality 10 and 11 with windowBits 29 and 30 are always std::errc::not_enough_memory.
    bool largeWindow = false;
};

// What Compressor::compress does after taking its input.
enum class Operation {
    Process = BROTLI_OPERATION_PROCESS, // brotli decides when to write
    Flush = BROTLI_OPERATION_FLUSH,     // everything so far can then be decompressed
    Finish = BROTLI_OPERATION_FINISH,   // ends the stream
};

// What one streaming call did.
struct Step {
    std::size_t read;    // bytes taken from the front of `in`
    std::size_t written; // bytes put at the front of `out`
    bool done;           // see Compressor::compress, Decompressor::decompress
};

} // namespace brotli

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace brotli { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace brotli { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What every function reads: a std::string, std::string_view or literal (without the NUL at its end), a std::vector, std::array
// or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

// Decompressed bytes as text, without a copy: std::string s(asText(bytes)). Valid as long as the bytes.
inline std::string_view asText(span<const std::uint8_t> bytes) noexcept
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

namespace detail {

inline unexpected<Error> fail(std::error_code e) { return unexpected<Error>(Error{e, e.message()}); }
inline unexpected<Error> fail(std::errc e, const char* why)
{
    return unexpected<Error>(Error{std::make_error_code(e), why});
}
inline unexpected<Error> noMemory() { return fail(std::make_error_code(std::errc::not_enough_memory)); }
inline unexpected<Error> movedFrom() { return fail(std::errc::invalid_argument, "the object was moved from"); }

// NULL if the options are good. C clamps them, and drops a large window at a low quality, without a word.
inline const char* problem(const Options& o) noexcept
{
    if (o.quality < BROTLI_MIN_QUALITY || o.quality > BROTLI_MAX_QUALITY)
        return "the quality is not in 0..11";
    if (o.windowBits < BROTLI_MIN_WINDOW_BITS || o.windowBits > BROTLI_LARGE_MAX_WINDOW_BITS)
        return "windowBits is not in 10..24, or 10..30 with largeWindow";
    if (o.windowBits > BROTLI_MAX_WINDOW_BITS && !o.largeWindow)
        return "windowBits over 24 needs largeWindow";
    if (o.windowBits > BROTLI_MAX_WINDOW_BITS && o.quality < 3)
        return "windowBits over 24 needs quality 3 or more";
    return nullptr;
}

// Owns a BrotliEncoderState and gives it memory. After one failed allocation C can say TRUE and end the stream
// without the data. It can also go on allocating, over the end of its own table of 256 pointers, and free some
// twice. So the first failure is remembered here, and every later allocation fails too: then C is safe.
struct Encoder {
    bool failed = false;
    BrotliEncoderState* const state = BrotliEncoderCreateInstance(allocate, release, this);

    Encoder() = default;
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;
    ~Encoder() { BrotliEncoderDestroyInstance(state); }

    static void* allocate(void* self, std::size_t size) noexcept
    {
        auto* const e = static_cast<Encoder*>(self);
        void* const p = e->failed ? nullptr : ::operator new(size, std::nothrow);
        e->failed = !p;
        return p;
    }
    static void release(void*, void* p) noexcept { ::operator delete(p); }
};

struct Free {
    void operator()(BrotliDecoderState* s) const noexcept { BrotliDecoderDestroyInstance(s); }
};

} // namespace detail

// Streaming compressor for one stream. Owns a BrotliEncoderState; move-only. After a move from it every call
// gives std::errc::invalid_argument.
class Compressor {
public:
    // Errors: std::errc::invalid_argument (see Options), not_enough_memory.
    static Result<Compressor> create(Options options = {})
    {
        if (const char* why = detail::problem(options))
            return detail::fail(std::errc::invalid_argument, why);
        // The size of C's tree for quality 10 and 11. When it wraps to 0, C allocates nothing and writes through NULL.
        if (options.quality > 9 && (std::size_t{8} << options.windowBits) == 0)
            return detail::fail(std::errc::not_enough_memory, "quality 10 and 11 with windowBits over 28 need 64 bits");
        Compressor c;
        if (!c.ctx_ || !c.ctx_->state)
            return detail::noMemory();
        BrotliEncoderState* const s = c.ctx_->state;
        BrotliEncoderSetParameter(s, BROTLI_PARAM_QUALITY, static_cast<std::uint32_t>(options.quality));
        BrotliEncoderSetParameter(s, BROTLI_PARAM_LGWIN, static_cast<std::uint32_t>(options.windowBits));
        BrotliEncoderSetParameter(s, BROTLI_PARAM_MODE, static_cast<std::uint32_t>(options.mode));
        // As BrotliEncoderCompress: a window that fits in standard brotli gives a standard stream.
        BrotliEncoderSetParameter(s, BROTLI_PARAM_LARGE_WINDOW, options.windowBits > BROTLI_MAX_WINDOW_BITS);
        return c;
    }

    // One BrotliEncoderCompressStream call; call again with the part of `in` not yet read and the same `op`
    // until Step::done: all of `in` is read and all output so far written. After Finish: the stream is complete.
    // Errors: std::errc::operation_not_permitted (more input after Finish, or before a Flush is done; nothing
    // is lost, go on without it), not_enough_memory (the stream is lost, every later call gives it too).
    Result<Step> compress(Input in, span<std::uint8_t> out, Operation op)
    {
        if (!ctx_) // C would crash
            return detail::movedFrom();
        BrotliEncoderState* const s = ctx_->state;
        std::size_t inLeft = in.size(), outLeft = out.size();
        const std::uint8_t* from = in.data();
        std::uint8_t* to = out.data();
        const bool ok = BrotliEncoderCompressStream(s, static_cast<BrotliEncoderOperation>(op), &inLeft, &from,
                                                    &outLeft, &to, nullptr) != BROTLI_FALSE;
        if (ctx_->failed) // whatever C says
            return detail::noMemory();
        if (!ok)
            return detail::fail(std::errc::operation_not_permitted, "more input after Finish or inside a Flush");
        const bool done = inLeft == 0 && !BrotliEncoderHasMoreOutput(s) &&
                          (op != Operation::Finish || BrotliEncoderIsFinished(s));
        return Step{in.size() - inLeft, out.size() - outLeft, done};
    }

private:
    Compressor() : ctx_(new (std::nothrow) detail::Encoder) {}
    std::unique_ptr<detail::Encoder> ctx_;
};

// Streaming decompressor for one stream. Owns a BrotliDecoderState; move-only. After corrupt data or a failed
// allocation every later call gives the same error, after a move from it std::errc::invalid_argument.
class Decompressor {
public:
    // largeWindow: also takes streams made with windowBits over 24, which can need up to 1 GiB of memory
    // instead of 16 MiB. Errors: std::errc::not_enough_memory.
    static Result<Decompressor> create(bool largeWindow = false)
    {
        Decompressor d;
        if (!d.ctx_)
            return detail::noMemory();
        BrotliDecoderSetParameter(d.ctx_.get(), BROTLI_DECODER_PARAM_LARGE_WINDOW, largeWindow);
        return d;
    }

    // One BrotliDecoderDecompressStream call; call again with the part of `in` not yet read and more room.
    // Step::done: the stream is complete and fully written; bytes after it stay unread in `in`.
    // At the end of your input call finish(): only it can tell that the data was cut short.
    // Errors: FORMAT_* (corrupt or not brotli), trailing_data (more input after Step::done, which C would leave
    // unread in every call), ALLOC_*. After an error nothing in `out` counts.
    Result<Step> decompress(Input in, span<std::uint8_t> out)
    {
        BrotliDecoderState* const s = ctx_.get();
        if (!s) // C would crash
            return detail::movedFrom();
        if (!in.empty() && BrotliDecoderIsFinished(s))
            return detail::fail(errc::trailing_data);
        std::size_t inLeft = in.size(), outLeft = out.size();
        const std::uint8_t* from = in.data();
        std::uint8_t* to = out.data();
        const BrotliDecoderResult r = BrotliDecoderDecompressStream(s, &inLeft, &from, &outLeft, &to, nullptr);
        if (r == BROTLI_DECODER_RESULT_ERROR)
            return detail::fail(static_cast<errc>(BrotliDecoderGetErrorCode(s)));
        return Step{in.size() - inLeft, out.size() - outLeft, r == BROTLI_DECODER_RESULT_SUCCESS};
    }

    // Says whether all is well when there is no more input. Errors: NEEDS_MORE_INPUT (the data was cut short),
    // NEEDS_MORE_OUTPUT (there is more to write: call decompress with room), the error of an earlier call.
    Result<void> finish() const
    {
        if (!ctx_)
            return detail::movedFrom();
        const BrotliDecoderErrorCode last = BrotliDecoderGetErrorCode(ctx_.get()); // of the last call
        if (last == BROTLI_DECODER_SUCCESS)
            return {};
        if (last == BROTLI_DECODER_NEEDS_MORE_OUTPUT)
            return unexpected<Error>(Error{errc::NEEDS_MORE_OUTPUT, "not all of the decompressed data was taken"});
        return detail::fail(last == BROTLI_DECODER_NO_ERROR ? errc::NEEDS_MORE_INPUT : static_cast<errc>(last));
    }

private:
    friend Result<Bytes> decompress(Input src, std::size_t maxSize, bool largeWindow);
    Decompressor() : ctx_(BrotliDecoderCreateInstance(nullptr, nullptr, nullptr)) {}
    std::unique_ptr<BrotliDecoderState, detail::Free> ctx_;
};

// Compresses all of src into one brotli stream, the same as BrotliEncoderCompress gives.
// Errors: std::errc::invalid_argument (see Options), not_enough_memory. Like any std::vector, the output can
// throw std::bad_alloc.
inline Result<Bytes> compress(Input src, Options options = {})
{
    auto c = Compressor::create(options);
    if (!c)
        return unexpected<Error>(c.error());
    Bytes out(BrotliEncoderMaxCompressedSize(src.size()));
    const auto step = c->compress(src, out, Operation::Finish);
    if (!step)
        return unexpected<Error>(step.error());
    std::size_t n = step->written;
    // BrotliEncoderCompress has its own ways with empty data and with noise that quality 0 or 1 made longer than
    // the bound (it stores that). It is not used for the rest: it allocates without detail::Encoder.
    if (src.empty() || !step->done) {
        n = out.size();
        if (!BrotliEncoderCompress(options.quality, options.windowBits, static_cast<BrotliEncoderMode>(options.mode),
                                   src.size(), src.data(), &n, out.data()))
            return detail::noMemory();
    }
    out.resize(n);
    out.shrink_to_fit(); // the buffer was sized for the worst case; the output is usually far smaller
    return out;
}

// Decompresses the one stream in src into at most maxSize bytes: a few bytes can hold gigabytes. The result
// grows with the data; the decoder itself takes up to 16 MiB. largeWindow: as in Decompressor::create.
// Errors: NEEDS_MORE_OUTPUT (more than maxSize bytes), NEEDS_MORE_INPUT (src is cut short or empty),
// trailing_data (something follows the stream; C ignores it), FORMAT_* (corrupt or not brotli), ALLOC_*,
// std::errc::not_enough_memory. Like any std::vector, the output can throw std::bad_alloc.
inline Result<Bytes> decompress(Input src, std::size_t maxSize, bool largeWindow = false)
{
    auto d = Decompressor::create(largeWindow);
    if (!d)
        return unexpected<Error>(d.error());
    BrotliDecoderState* const s = d->ctx_.get();
    Bytes out;
    for (;;) {
        const auto step = d->decompress(src, {}); // without room the output waits in the decoder
        if (!step)
            return unexpected<Error>(step.error());
        src = src.subspan(step->read);
        if (step->done && !src.empty())
            return detail::fail(errc::trailing_data);
        if (step->done)
            return out;
        if (BrotliDecoderGetErrorCode(s) == BROTLI_DECODER_NEEDS_MORE_INPUT)
            return detail::fail(errc::NEEDS_MORE_INPUT);
        std::size_t n = 0; // as much as there is in one piece
        const std::uint8_t* const piece = BrotliDecoderTakeOutput(s, &n);
        if (n > maxSize - out.size())
            return detail::fail(errc::NEEDS_MORE_OUTPUT);
        out.insert(out.end(), piece, piece + n);
    }
}

}} // namespace brotli::cxx23 or brotli::cxx17
