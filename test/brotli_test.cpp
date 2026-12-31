#undef NDEBUG // keep asserts in Release builds
#include <brotli/decode.h>
#include <brotli/encode.h>

// While this is true C gets no memory for a new state, in the wrapper too: that malloc cannot be replaced like the
// others below.
static bool createFails = false;
#define BrotliDecoderCreateInstance(a, f, o) (createFails ? nullptr : BrotliDecoderCreateInstance(a, f, o))
#define BrotliEncoderCompress(q, w, m, inSize, in, outSize, out) \
    (createFails ? BROTLI_FALSE : BrotliEncoderCompress(q, w, m, inSize, in, outSize, out))
#include <brotli.hpp>

#include <algorithm>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif

// The wrapper must behave exactly like the C API, above all on bad input: same output bytes, same counts, same
// BrotliDecoderErrorCode with C's text. Deliberate differences (fixes):
//  1. Options out of range are std::errc::invalid_argument. C clamps them silently, drops a large window at quality
//     0..2, and over 24 bits writes streams that standard decoders refuse; here that needs largeWindow.
//  2. Out of memory in the encoder is std::errc::not_enough_memory. In C the first failed allocation can give TRUE and
//     a valid empty stream, others give stored data, and with over 3 MB of input C frees pointers twice. (As brotli is
//     built by default it is exit(1) instead; CMakeLists.txt turns that off.) In a 32-bit program quality 10 and 11
//     with windowBits 29 and 30 always give it: C's tree would take 4 GiB or more, its size wraps to 0, and C writes
//     through NULL. (C can do it for up to 256 KiB given in one piece; the wrapper refuses that too.)
//  3. Data after the end of the stream is errc::trailing_data. BrotliDecoderDecompress ignores it, and
//     BrotliDecoderDecompressStream says SUCCESS for ever without reading it.
//  4. The one-shot decompress says what is wrong. BrotliDecoderDecompress only says ERROR, so the wrapper is compared
//     with BrotliDecoderDecompressStream, called once with a buffer of maxSize bytes.
//  5. A moved-from object gives std::errc::invalid_argument; C would dereference NULL.

static_assert(std::is_nothrow_move_constructible_v<brotli::Compressor> && !std::is_copy_constructible_v<brotli::Compressor>);
static_assert(std::is_nothrow_move_constructible_v<brotli::Decompressor> && !std::is_copy_constructible_v<brotli::Decompressor>);

static long failAt = -1;        // this allocation from now fails, counted from 0; negative: none
static long afterFailure = 0;   // allocations tried after the one that failed
static std::size_t largest = 0; // the biggest one so far
static bool mayAllocate(std::size_t size)
{
    afterFailure += failAt == -2;
    if (failAt == 0) {
        failAt = -2;
        return false;
    }
    failAt -= failAt > 0;
    largest = std::max(largest, size);
    return true;
}

// For the wrapper's encoder (and only for it: a vector uses the operator new that throws).
void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
    try {
        return mayAllocate(size) ? ::operator new(size) : nullptr;
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

// For the raw encoder and every decoder: brotli's own functions (c/common/platform.c), replaced. The linker then
// leaves that file of the static library out.
static std::set<void*> alive; // not freed yet, without the states: they come from malloc, but end here too
extern "C" void* BrotliDefaultAllocFunc(void*, std::size_t size)
{
    return mayAllocate(size) ? *alive.insert(std::malloc(size)).first : nullptr;
}
extern "C" void BrotliDefaultFreeFunc(void*, void* p)
{
    alive.erase(p);
    std::free(p);
}

namespace {

using brotli::Bytes;
using brotli::errc;
using brotli::Mode;
using brotli::Operation;
using brotli::Options;
using In = brotli::span<const std::uint8_t>;

int compared = 0, errors = 0;
constexpr std::uint8_t kFill = 0xEE; // output buffers start with this, one guard byte past the room
constexpr std::size_t kMB = 1 << 20;
constexpr int kFormatWindowBits = BROTLI_DECODER_ERROR_FORMAT_WINDOW_BITS;

Bytes bytes(std::string_view s) { return Bytes(s.begin(), s.end()); }
Bytes cut(const Bytes& b, std::size_t n) { return Bytes(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(n)); }
Bytes cat(const Bytes& a, const Bytes& b)
{
    Bytes all = a;
    all.insert(all.end(), b.begin(), b.end());
    return all;
}

std::uint32_t next(std::uint32_t& seed)
{
    seed = seed * 1664525u + 1013904223u;
    return seed >> 8;
}

Bytes noise(std::size_t n, std::uint32_t seed)
{
    Bytes v(n);
    for (auto& b : v)
        b = static_cast<std::uint8_t>(next(seed));
    return v;
}

// Words in random order: compresses into real blocks, unlike noise or runs. Some are in brotli's own dictionary.
Bytes text(std::size_t n, std::uint32_t seed)
{
    const std::string_view words[] = {"brotli ", "the ", "window ", "Information ", "block ", "\n", "0123456789 ", "x"};
    Bytes v;
    while (v.size() < n) {
        const std::string_view w = words[next(seed) % 8];
        v.insert(v.end(), w.begin(), w.end());
    }
    v.resize(n);
    return v;
}

// --- The raw C API ------------------------------------------------------------------------------------
struct Free {
    void operator()(BrotliEncoderState* s) const { BrotliEncoderDestroyInstance(s); }
    void operator()(BrotliDecoderState* s) const { BrotliDecoderDestroyInstance(s); }
};
using RawEncoder = std::unique_ptr<BrotliEncoderState, Free>;
using RawDecoder = std::unique_ptr<BrotliDecoderState, Free>;

RawEncoder rawEncoder(const Options& o)
{
    RawEncoder s(BrotliEncoderCreateInstance(nullptr, nullptr, nullptr));
    assert(s && BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_QUALITY, static_cast<std::uint32_t>(o.quality)));
    assert(BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_LGWIN, static_cast<std::uint32_t>(o.windowBits)));
    assert(BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_MODE, static_cast<std::uint32_t>(o.mode)));
    if (o.windowBits > 24)
        assert(BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_LARGE_WINDOW, 1));
    return s;
}

RawDecoder rawDecoder(bool largeWindow)
{
    RawDecoder s(BrotliDecoderCreateInstance(nullptr, nullptr, nullptr));
    assert(s && BrotliDecoderSetParameter(s.get(), BROTLI_DECODER_PARAM_LARGE_WINDOW, largeWindow));
    return s;
}

// BrotliEncoderCompress into a buffer of the size C recommends. Empty: C returned FALSE.
Bytes rawCompress(const Bytes& src, int quality, int windowBits, Mode mode = Mode::Generic)
{
    Bytes out(BrotliEncoderMaxCompressedSize(src.size()));
    std::size_t n = out.size();
    if (!BrotliEncoderCompress(quality, windowBits, static_cast<BrotliEncoderMode>(mode), src.size(), src.data(), &n, out.data()))
        n = 0;
    out.resize(n);
    return out;
}

// ----------------------------------------------------------------------------------------------------

bool is(const brotli::Error& e, std::errc code) { return e.code == std::make_error_code(code) && !e.message.empty(); }
bool is(const brotli::Error& e, errc code)
{
    return e.code == std::error_code(static_cast<int>(code), brotli::category()) && e.message == e.code.message();
}
// The wrapper's error is exactly the C code, in the brotli category; a real C error also has C's text.
bool same(const brotli::Error& e, int raw)
{
    return is(e, static_cast<errc>(raw)) &&
           (raw > 0 || "_" + e.message == BrotliDecoderErrorString(static_cast<BrotliDecoderErrorCode>(raw)));
}

void sameCompress(const Bytes& src, const Options& o)
{
    ++compared;
    const auto ours = brotli::compress(src, o);
    assert(ours && !ours->empty() && *ours == rawCompress(src, o.quality, o.windowBits, o.mode));
}

// decompress(src, maxSize) against one call of the C decoder with a buffer of maxSize bytes. Returns C's code.
int sameDecompress(const Bytes& src, std::size_t maxSize, bool largeWindow = false)
{
    static Bytes buf(4 * kMB + 1); // allocated once: most cases need megabytes of room and use few
    assert(maxSize < buf.size());
    ++compared;
    buf[maxSize] = kFill;
    const RawDecoder raw = rawDecoder(largeWindow);
    std::size_t inLeft = src.size(), outLeft = maxSize, total = 0;
    const std::uint8_t* from = src.data();
    std::uint8_t* to = buf.data();
    const auto r = BrotliDecoderDecompressStream(raw.get(), &inLeft, &from, &outLeft, &to, &total);
    const int code = BrotliDecoderGetErrorCode(raw.get());
    assert(buf[maxSize] == kFill);

    if (!largeWindow) { // fix 4: C's own one-shot function says yes in the same cases, and no more than that
        static Bytes other(buf.size());
        std::size_t n = maxSize;
        const auto oneShot = BrotliDecoderDecompress(src.size(), src.data(), &n, other.data());
        assert((oneShot == BROTLI_DECODER_RESULT_SUCCESS) == (r == BROTLI_DECODER_RESULT_SUCCESS));
    }

    const auto ours = brotli::decompress(src, maxSize, largeWindow);
    if (r != BROTLI_DECODER_RESULT_SUCCESS) {
        ++errors;
        assert(!ours && same(ours.error(), code));
    } else if (inLeft != 0) { // fix 3
        ++errors;
        assert(!ours && is(ours.error(), errc::trailing_data));
    } else {
        assert(ours && ours->size() == total && std::equal(ours->begin(), ours->end(), buf.begin()));
    }
    return code;
}

// What one streaming call did on the C side.
struct Did {
    bool ok;
    std::size_t read, written;
    bool done;
};

// A raw encoder and a Compressor with the same options, called side by side.
class Compressors {
public:
    explicit Compressors(const Options& o) : raw_(rawEncoder(o)), ours_(brotli::orThrow(brotli::Compressor::create(o))) {}

    // The same call on both: same result, counts and bytes. Appends the bytes written to out.
    Did call(In in, std::size_t room, Operation op, Bytes& out)
    {
        ++compared;
        Bytes a(room + 1, kFill), b(room + 1, kFill);
        std::size_t inLeft = in.size(), outLeft = room;
        const std::uint8_t* from = in.data();
        std::uint8_t* to = a.data();
        const bool ok = BrotliEncoderCompressStream(raw_.get(), static_cast<BrotliEncoderOperation>(op), &inLeft, &from,
                                                    &outLeft, &to, nullptr) != 0;
        const auto s = ours_.compress(in, brotli::span<std::uint8_t>(b.data(), room), op);
        assert(a == b && a.back() == kFill);
        const Did d{ok, in.size() - inLeft, room - outLeft,
                    op == Operation::Finish ? BrotliEncoderIsFinished(raw_.get()) != 0
                                            : inLeft == 0 && !BrotliEncoderHasMoreOutput(raw_.get())};
        if (!ok) {
            ++errors;
            assert(d.read == 0 && d.written == 0 && !s && is(s.error(), std::errc::operation_not_permitted));
            return d;
        }
        assert(s && s->read == d.read && s->written == d.written && s->done == d.done);
        out.insert(out.end(), a.begin(), a.begin() + static_cast<std::ptrdiff_t>(d.written));
        return d;
    }

    // Repeats the call, as a user would, until it is done.
    void all(In in, std::size_t room, Operation op, Bytes& out)
    {
        for (Did d{}; !d.done; in = in.subspan(d.read)) {
            d = call(in, room, op, out);
            assert(d.ok && (d.done || d.read || d.written));
        }
    }

private:
    RawEncoder raw_;
    brotli::Compressor ours_;
};

// Streaming compression side by side: `src` in pieces of inStep bytes, `room` bytes of output per call, one Flush
// halfway, then Finish.
Bytes sameStreamCompress(const Bytes& src, const Options& o, std::size_t inStep, std::size_t room)
{
    Compressors c(o);
    Bytes out;
    const std::size_t half = src.size() / 2;
    for (std::size_t at = 0; at < src.size(); at += std::min(inStep, src.size() - at)) {
        const In piece = In(src).subspan(at, std::min(inStep, src.size() - at));
        const bool flush = at <= half && half < at + piece.size();
        c.all(piece, room, flush ? Operation::Flush : Operation::Process, out);
        if (flush) { // everything read so far can be decompressed now, although the stream is not complete
            auto d = brotli::orThrow(brotli::Decompressor::create(o.largeWindow));
            Bytes back(src.size() + 1);
            const brotli::Step s = brotli::orThrow(d.decompress(out, back));
            assert(!s.done && s.read == out.size() && s.written == at + piece.size());
            assert(std::equal(back.begin(), back.begin() + static_cast<std::ptrdiff_t>(s.written), src.begin()));
        }
    }
    c.all({}, room, Operation::Finish, out);
    // After the end: nothing more comes, and new input is refused, again and again.
    const Bytes x{'x'};
    for (int i = 0; i < 2; ++i)
        for (Operation op : {Operation::Process, Operation::Flush, Operation::Finish}) {
            const Did d = c.call({}, 100, op, out);
            assert(d.ok && d.written == 0 && d.done);
            assert(!c.call(x, 100, op, out).ok);
        }
    return out;
}

// Streaming decompression side by side: pieces of inStep bytes, `room` bytes of output per call. Stops at the end,
// at an error, or when all is read and nothing more comes. Checks finish() and calls after the end or an error.
int sameStreamDecompress(const Bytes& src, std::size_t inStep, std::size_t room, Bytes& out, bool largeWindow = false)
{
    const RawDecoder raw = rawDecoder(largeWindow);
    auto ours = brotli::orThrow(brotli::Decompressor::create(largeWindow));
    assert(is(ours.finish().error(), errc::NEEDS_MORE_INPUT)); // nothing yet
    Bytes a(room + 1, kFill), b(room + 1, kFill);
    BrotliDecoderResult r{};
    const auto call = [&](In in) {
        ++compared;
        std::fill(a.begin(), a.end(), kFill);
        std::fill(b.begin(), b.end(), kFill);
        std::size_t inLeft = in.size(), outLeft = room;
        const std::uint8_t* from = in.data();
        std::uint8_t* to = a.data();
        r = BrotliDecoderDecompressStream(raw.get(), &inLeft, &from, &outLeft, &to, nullptr);
        const auto s = ours.decompress(in, brotli::span<std::uint8_t>(b.data(), room));
        assert(a == b && a.back() == kFill);
        Did d{r != BROTLI_DECODER_RESULT_ERROR, in.size() - inLeft, room - outLeft, r == BROTLI_DECODER_RESULT_SUCCESS};
        const int code = BrotliDecoderGetErrorCode(raw.get());
        const auto end = ours.finish();
        if (!d.ok) {
            ++errors;
            assert(!s && same(s.error(), code) && same(end.error(), code));
            return d;
        }
        assert(s && s->read == d.read && s->written == d.written && s->done == d.done);
        assert(end.has_value() == d.done && (d.done || end.error().code == static_cast<errc>(code)));
        out.insert(out.end(), a.begin(), a.begin() + static_cast<std::ptrdiff_t>(d.written));
        return d;
    };
    In rest(src);
    Did d{};
    do {
        d = call(rest.first(std::min(inStep, rest.size())));
        rest = rest.subspan(d.read);
    } while (d.ok && !d.done && (d.read || d.written));
    const int code = BrotliDecoderGetErrorCode(raw.get());
    const Bytes x{'x'};
    if (!d.ok) // the error stays
        for (const In in : {In(x), In(), In(src)})
            assert(!call(in).ok && BrotliDecoderGetErrorCode(raw.get()) == code);
    if (d.done) {
        assert(call({}).done);
        std::size_t inLeft = 1, outLeft = 0; // fix 3: C would go on like this for ever
        const std::uint8_t* from = x.data();
        assert(BrotliDecoderDecompressStream(raw.get(), &inLeft, &from, &outLeft, nullptr, nullptr) ==
                   BROTLI_DECODER_RESULT_SUCCESS && inLeft == 1);
        for (int i = 0; i < 2; ++i)
            assert(is(ours.decompress(x, b).error(), errc::trailing_data));
        assert(call({}).done && ours.finish()); // the stream itself is still good
    }
    return code;
}

const Options kSome[] = {{0}, {1}, {2}, {5}, {9}, {11}, {11, 22, Mode::Font}};

void testOptions(const Bytes& src)
{
    // Fix 1. C takes every one of these.
    for (const Options& bad : std::initializer_list<Options>{{INT_MIN}, {-1}, {12}, {INT_MAX}, {5, INT_MIN}, {5, 0}, {5, 9}, {5, 25},
                              {5, 30}, {5, 31}, {5, INT_MAX}, {5, 31, Mode::Generic, true}, {5, 9, Mode::Generic, true},
                              {2, 25, Mode::Generic, true}, {0, 30, Mode::Generic, true}}) {
        assert(!rawCompress(src, bad.quality, bad.windowBits).empty());
        assert(is(brotli::compress(src, bad).error(), std::errc::invalid_argument));
        assert(is(brotli::Compressor::create(bad).error(), std::errc::invalid_argument));
    }
    // What C does with them: takes the nearest value, and leaves standard brotli.
    assert(rawCompress(src, 99, 22) == rawCompress(src, 11, 22) && rawCompress(src, -1, 22) == rawCompress(src, 0, 22));
    assert(rawCompress(src, 2, 30) == rawCompress(src, 2, 24));
    assert(sameDecompress(rawCompress(src, 5, 25), src.size()) == kFormatWindowBits);

    // Large window: needs the option on both sides, and changes nothing up to 24 bits.
    for (int quality : {3, 5, 9, 11})
        for (int windowBits : {10, 24, 25, 26}) { // 27 takes too much for two encoders in a 32-bit program
            const Options large{quality, windowBits, Mode::Generic, true};
            sameCompress(src, large);
            const Bytes packed = brotli::orThrow(brotli::compress(src, large));
            assert(sameDecompress(packed, src.size()) == (windowBits > 24 ? kFormatWindowBits : int{BROTLI_DECODER_SUCCESS}));
            assert(sameDecompress(packed, src.size(), true) == BROTLI_DECODER_SUCCESS);
            assert(brotli::decompress(packed, src.size(), true) == src);
            const Bytes stream = sameStreamCompress(src, large, 700, 100);
            assert(brotli::decompress(stream, src.size(), true) == src);
            assert((brotli::decompress(stream, src.size()) == src) == (windowBits <= 24));
            for (std::size_t n = 0; n < packed.size(); n += 1 + packed.size() / 50) {
                sameDecompress(cut(packed, n), src.size(), true);
                Bytes damaged = packed;
                damaged[n] = static_cast<std::uint8_t>(~damaged[n]);
                sameDecompress(damaged, src.size(), true);
            }
        }
    // Fix 2, without a failed allocation: a size that wraps to 0 in a 32-bit program. Nothing is refused in 64 bits.
    const int most = sizeof(std::size_t) == 4 ? 28 : 30;
    for (int quality : {9, 10, 11})
        for (int windowBits : {28, 29, 30}) {
            const auto c = brotli::Compressor::create({quality, windowBits, Mode::Generic, true});
            if (quality > 9 && windowBits > most)
                assert(!c && is(c.error(), std::errc::not_enough_memory));
            else
                assert(c);
        }
    const Options standard; // the defaults are C's
    assert(brotli::compress(src) == rawCompress(src, BROTLI_DEFAULT_QUALITY, BROTLI_DEFAULT_WINDOW));
    assert(standard.quality == 11 && standard.windowBits == 22 && standard.mode == Mode::Generic && !standard.largeWindow);
}

void testCompress(const std::vector<Bytes>& inputs)
{
    for (const Bytes& src : inputs)
        for (int quality = 0; quality <= 11; ++quality)
            for (int windowBits : {10, 11, 16, 17, 18, 22, 24}) {
                if (src.size() > 5000 && (quality > 9 || (quality > 1 && quality % 3) || (windowBits != 10 && windowBits != 22)))
                    continue; // slow, and adds nothing over the small inputs
                sameCompress(src, {quality, windowBits});
                if (quality >= 9 && windowBits == 22) {
                    sameCompress(src, {quality, windowBits, Mode::Font});
                    sameCompress(src, {quality, windowBits, Mode::Text});
                }
            }
    // Noise at quality 0 and 1 can come out longer than C promises; then C stores it, and so must the wrapper.
    // When C cannot (it has no memory for that second try), the wrapper must not return the cut stream of the first.
    int stored = 0, lost = 0;
    for (std::uint32_t i = 0; i < 2000; ++i) {
        const Bytes src = noise(1900 + i % 1100, i);
        const Options o{static_cast<int>(i % 2), 10 + static_cast<int>(i % 3)};
        sameCompress(src, o);
        const Bytes out = brotli::orThrow(brotli::compress(src, o));
        stored += out.size() > src.size() && std::equal(src.begin(), src.end(), out.end() - 1 - static_cast<std::ptrdiff_t>(src.size()));
        createFails = true;
        const auto once = brotli::compress(src, o);
        createFails = false;
        assert(once ? *once == out : is(once.error(), std::errc::not_enough_memory));
        lost += !once;
    }
    assert(stored > 0 && lost > 0);
}

// Valid, cut, damaged and foreign data.
std::vector<Bytes> makeStreams(const std::vector<Bytes>& inputs)
{
    std::vector<Bytes> streams;
    for (const Bytes& src : inputs)
        for (int quality : {1, 5, 9})
            streams.push_back(rawCompress(src, quality, 18));
    const Bytes hello = bytes("hello hello hello, brotli! the the the time of Information");
    const Bytes words = text(3000, 3);
    const Bytes goods[] = {rawCompress(hello, 11, 22), rawCompress(words, 11, 22), rawCompress(words, 5, 16), rawCompress(words, 1, 10),
                           rawCompress(noise(300, 9), 5, 22), sameStreamCompress(words, {5, 10}, SIZE_MAX, 100)};
    for (const Bytes& good : goods) {
        for (std::size_t n = 0; n < good.size(); ++n) // every cut, including nothing at all
            streams.push_back(cut(good, n));
        for (std::size_t i = 0; i < good.size(); ++i) // every byte damaged, two ways
            for (int mask : {0x01, 0xFF}) {
                Bytes c = good;
                c[i] = static_cast<std::uint8_t>(c[i] ^ mask);
                streams.push_back(std::move(c));
            }
        for (const Bytes& after : {Bytes{0}, bytes("x"), good, noise(1000, 1)}) // something after the end
            streams.push_back(cat(good, after));
    }
    std::uint32_t seed = 5;
    for (std::size_t i = 0; i < 3000; ++i) { // a few random bytes replaced
        Bytes c = goods[1 + i % 3];
        for (std::uint32_t k = next(seed) % 4 + 1; k > 0; --k)
            c[next(seed) % c.size()] = static_cast<std::uint8_t>(next(seed));
        streams.push_back(std::move(c));
    }
    for (std::uint32_t i = 0; i < 3000; ++i) // noise is not brotli
        streams.push_back(noise(i % 40, i));
    for (int first = 0; first < 256; ++first) // every first byte: the window, then the start of a block
        for (int second : {0x00, 0x03, 0x5A, 0xFF})
            streams.push_back({static_cast<std::uint8_t>(first), static_cast<std::uint8_t>(second), 0x80, 0xFF, 0x03});
    for (std::string_view foreign : {"PK\x03\x04 zip", "\x1f\x8b\x08 gzip", "\x28\xb5\x2f\xfd zstd", "<html></html>"})
        streams.push_back(bytes(foreign));
    return streams;
}

void testDecompress(const std::vector<Bytes>& streams)
{
    bool seen[64] = {};
    for (const Bytes& src : streams) {
        std::size_t total = 0;
        {
            Bytes out;
            sameStreamDecompress(src, SIZE_MAX, 70000, out);
            total = out.size();
        }
        for (std::size_t maxSize : {total, total - (total > 0), total + 1, std::size_t{0}, 2 * kMB}) {
            const int code = sameDecompress(src, maxSize);
            seen[code + 32] = true;
        }
        if (src.size() < 200)
            for (std::size_t inStep : {std::size_t{1}, std::size_t{7}})
                for (std::size_t room : {std::size_t{1}, std::size_t{100}}) {
                    Bytes out;
                    sameStreamDecompress(src, inStep, room, out);
                }
    }
    int kinds = 0;
    for (bool s : seen)
        kinds += s;
    std::printf("decompress same as C API: %d cases (%d errors), %d kinds of result\n", compared, errors, kinds);
    assert(kinds >= 15); // or the damaged data above would not test much
}

void testStreams(const std::vector<Bytes>& inputs)
{
    for (const Bytes& src : inputs)
        for (const Options& o : kSome)
            for (std::size_t inStep : {std::size_t{1}, std::size_t{4093}, SIZE_MAX})
                for (std::size_t room : {std::size_t{1}, std::size_t{4093}, src.size() + 1000}) {
                    if (src.size() > 5000 && (inStep == 1 || room == 1 || o.quality > 9))
                        continue; // a call per byte: slow and adds nothing over the small inputs
                    if (src.size() > 100 && inStep == 1 && room == 1)
                        continue;
                    const Bytes out = sameStreamCompress(src, o, inStep, room);
                    Bytes back;
                    assert(sameStreamDecompress(out, inStep, room, back) == BROTLI_DECODER_SUCCESS && back == src);
                    assert(brotli::decompress(out, src.size()) == src);
                }

    // Random calls, right and wrong: any operation, with or without input, with any room. An error changes nothing.
    std::uint32_t seed = 11;
    int refused = 0;
    for (int round = 0; round < 300; ++round) {
        const Options o{round % 11, 10 + round % 15};
        Compressors c(o);
        Bytes out, taken;
        for (int i = 0; i < 30; ++i) {
            const Bytes in = text(next(seed) % 3 ? next(seed) % 2000 : 0, seed);
            const std::size_t room = next(seed) % 3 ? next(seed) % 700 : 0;
            // Finish only near the end: after it nothing is accepted
            const Did d = c.call(in, room, static_cast<Operation>(next(seed) % (i < 25 ? 2 : 3)), out);
            refused += !d.ok;
            taken.insert(taken.end(), in.begin(), in.begin() + static_cast<std::ptrdiff_t>(d.read));
        }
        c.all({}, 5000, Operation::Finish, out);
        assert(brotli::decompress(out, taken.size()) == taken);
    }
    assert(refused > 100);

    // A Finish that takes over from an unfinished Flush is not done with the Flush, although all is written.
    Compressors c({5});
    Bytes out;
    const Bytes src = noise(5000, 1);
    assert(!c.call(src, 10, Operation::Flush, out).done);
    const Did d = c.call({}, 10000, Operation::Finish, out);
    assert(d.ok && d.written && !d.done);
    c.all({}, 10000, Operation::Finish, out);
    assert(brotli::decompress(out, src.size()) == src);
}

void testDecompressorFinish()
{
    const Bytes src = text(5000, 1), packed = rawCompress(src, 5, 22);
    auto d = brotli::orThrow(brotli::Decompressor::create());
    Bytes buf(100), rest(5000);
    const brotli::Step s = brotli::orThrow(d.decompress(packed, buf));
    assert(!s.done && s.written == 100);
    const brotli::Error more = d.finish().error(); // the output is not all taken
    assert(more.code == errc::NEEDS_MORE_OUTPUT && more.message == "not all of the decompressed data was taken");
    assert(brotli::orThrow(d.decompress(In(packed).subspan(s.read), rest)).done && d.finish());
}

// Fix 2: every allocation in turn fails.
void testMemory()
{
    for (const Bytes& src : {text(1000, 1), text(300000, 2), noise(4 * kMB, 3)})
        for (const Options& o : {Options{0}, Options{1}, Options{2, 10}, Options{5}, Options{9}, Options{11}}) {
            if (src.size() > 1000 && o.quality > (src.size() > kMB ? 2 : 9))
                continue;
            if (src.size() < kMB) { // C: the first allocation fails, and all data is gone without an error
                failAt = 0;
                const Bytes raw = rawCompress(src, o.quality, o.windowBits);
                failAt = -1;
                assert((brotli::decompress(raw, src.size()) == Bytes()) == (o.quality > 1));
            }
            int failed = 0;
            for (long k = 0;; ++k) { // one-shot
                failAt = k;
                afterFailure = 0;
                const auto ours = brotli::compress(src, o);
                const bool hit = failAt == -2;
                failAt = -1;
                if (!hit) {
                    assert(ours == rawCompress(src, o.quality, o.windowBits));
                    break;
                }
                ++failed;
                assert(afterFailure == 0 && is(ours.error(), std::errc::not_enough_memory)); // C got nothing more
            }
            for (long k = 0;; ++k) { // streaming: the first call that lost something says so, and all after it
                failAt = k;
                afterFailure = 0;
                auto c = brotli::Compressor::create(o);
                Bytes out(src.size() + 1000 + src.size() / 100);
                const auto half = c ? c->compress(In(src).first(500), brotli::span<std::uint8_t>(out).first(0), Operation::Process)
                                    : brotli::unexpected<brotli::Error>(c.error());
                const auto s = half ? c->compress(In(src).subspan(500), out, Operation::Finish) : half;
                const bool hit = failAt == -2;
                failAt = -1;
                if (!hit) {
                    assert(s && s->done && brotli::decompress(cut(out, s->written), src.size()) == src);
                    break;
                }
                assert(afterFailure == 0 && is(s.error(), std::errc::not_enough_memory));
                for (Operation op : {Operation::Process, Operation::Flush, Operation::Finish})
                    assert(!c || is(c->compress({}, out, op).error(), std::errc::not_enough_memory));
            }
            assert(alive.empty() && failed > 3);
        }
    const Bytes src = text(5000, 3), packed = rawCompress(src, 9, 22);
    int failed = 0;
    for (long k = 0;; ++k) {
        failAt = k;
        const auto ours = brotli::decompress(packed, src.size());
        const bool hit = failAt == -2;
        failAt = -1;
        assert(alive.empty());
        if (!hit) {
            assert(ours == src);
            break;
        }
        ++failed;
        assert(ours.error().code == std::errc::not_enough_memory && ours.error().code.category() == brotli::category());
        failAt = k;
        const RawDecoder raw = rawDecoder(false);
        std::size_t inLeft = packed.size(), outLeft = 0;
        const std::uint8_t* from = packed.data();
        assert(BrotliDecoderDecompressStream(raw.get(), &inLeft, &from, &outLeft, nullptr, nullptr) == BROTLI_DECODER_RESULT_ERROR);
        failAt = -1;
        assert(same(ours.error(), BrotliDecoderGetErrorCode(raw.get())));
    }
    assert(failed > 3);

    createFails = true;
    assert(is(brotli::Decompressor::create().error(), std::errc::not_enough_memory));
    assert(is(brotli::decompress(packed, src.size()).error(), std::errc::not_enough_memory));
    createFails = false;

    // A bomb: 30 MB in a few bytes. It stops at the limit, and the decoder never takes more than the window.
    const Bytes zeros(30 * kMB, 0), bomb = rawCompress(zeros, 5, 22);
    assert(bomb.size() < 100);
    largest = 0;
    assert(is(brotli::decompress(bomb, kMB).error(), errc::NEEDS_MORE_OUTPUT));
    assert(is(brotli::decompress(bomb, zeros.size() - 1).error(), errc::NEEDS_MORE_OUTPUT));
    assert(brotli::decompress(bomb, zeros.size()) == zeros && brotli::decompress(bomb, SIZE_MAX) == zeros);
    assert(largest < (1 << 22) + 1000);
    // The compressed result does not keep the buffer for the worst case.
    assert(brotli::compress(zeros, {1})->capacity() < 10000);
}

// The wrapper's names have C's values. The tests above cast from one to the other, so they would not see two swapped.
// This is C's own list: a new code without an errc does not compile.
#define SAME_ERROR_FORMAT_(NAME, CODE) static_assert(static_cast<int>(errc::FORMAT_##NAME) == CODE);
#define SAME_ERROR_ALLOC_(NAME, CODE) static_assert(static_cast<int>(errc::ALLOC_##NAME) == CODE);
#define SAME_ERROR_(NAME, CODE) static_assert(static_cast<int>(errc::NAME) == CODE);
#define SAME_(NAME, CODE) // no errors in C; two of them are in errc
#define SAME(PREFIX, NAME, CODE) SAME##PREFIX(NAME, CODE)
#define NOTHING
BROTLI_DECODER_ERROR_CODES_LIST(SAME, NOTHING)
static_assert(static_cast<int>(errc::NEEDS_MORE_INPUT) == BROTLI_DECODER_NEEDS_MORE_INPUT);
static_assert(static_cast<int>(errc::NEEDS_MORE_OUTPUT) == BROTLI_DECODER_NEEDS_MORE_OUTPUT);
static_assert(static_cast<int>(Mode::Generic) == BROTLI_MODE_GENERIC && static_cast<int>(Mode::Text) == BROTLI_MODE_TEXT &&
              static_cast<int>(Mode::Font) == BROTLI_MODE_FONT);

#define ROW(PREFIX, NAME, CODE) {CODE, #PREFIX #NAME},
void testErrors()
{
    const struct {
        int code;
        std::string_view text;
    } all[] = {BROTLI_DECODER_ERROR_CODES_LIST(ROW, NOTHING)}; // C's own list, so a new code is seen here
    for (const auto& c : all) {
        const std::error_code e(c.code, brotli::category());
        assert((e == std::errc::bad_message) == (c.text.find("_ERROR_FORMAT_") == 0 || c.text == "_NEEDS_MORE_INPUT"));
        assert((e == std::errc::not_enough_memory) == (c.text.find("_ERROR_ALLOC_") == 0));
        assert(c.code >= 0 || "_" + e.message() == c.text);
    }
    assert(std::error_code(12345, brotli::category()).message() == "INVALID"); // C's text for no code of its own
    assert(make_error_code(errc::trailing_data) == std::errc::bad_message);
    // The wrapper's own texts
    assert(make_error_code(errc::NEEDS_MORE_INPUT).message() == "the data ends before the end of the brotli stream");
    assert(make_error_code(errc::NEEDS_MORE_OUTPUT).message() == "the decompressed data is over the size limit");
    assert(make_error_code(errc::trailing_data).message() == "something follows the end of the brotli stream");

    const brotli::Error e = brotli::decompress("\x11 not brotli", 100).error();
    assert(e.code == errc::FORMAT_WINDOW_BITS && e.code == std::errc::bad_message && e.code.value() == kFormatWindowBits);
    assert(e.code.category().name() == std::string_view("brotli") && e.message == "ERROR_FORMAT_WINDOW_BITS");
    std::printf("error: %s\n", e.message.c_str());
    bool thrown = false;
    try {
        brotli::orThrow(brotli::compress("x", {99}));
    } catch (const std::system_error& ex) {
        thrown = ex.code() == std::errc::invalid_argument && std::string_view(ex.what()).find("quality") != std::string_view::npos;
    }
    assert(thrown);

    // Fix 5
    const Bytes src = text(100, 1), packed = rawCompress(src, 5, 22);
    auto c = brotli::orThrow(brotli::Compressor::create());
    auto d = brotli::orThrow(brotli::Decompressor::create());
    brotli::Compressor c2 = std::move(c);
    brotli::Decompressor d2 = std::move(d);
    Bytes buf(200);
    assert(is(c.compress(src, buf, Operation::Finish).error(), std::errc::invalid_argument));
    assert(is(d.decompress(packed, buf).error(), std::errc::invalid_argument) && is(d.finish().error(), std::errc::invalid_argument));
    assert(c2.compress(src, buf, Operation::Finish)->done && d2.decompress(packed, buf)->done);
    d = brotli::orThrow(brotli::Decompressor::create()); // assigning a live one makes it usable again
    assert(d.decompress(packed, buf)->done && d.finish());
}

// Text goes in and comes out without a cast; every kind of input gives the same stream as C.
void testText()
{
    using brotli::Input;
    const std::string plain = "plain text, plain text";
    const Bytes data = bytes(plain), packed = rawCompress(data, 11, 22);
    const char literal[] = "plain text, plain text"; // its NUL is not data
    // The pairs are what a span takes in braces: compress({pointer, size}).
    for (const Input in : {Input(plain), Input(std::string_view(plain)), Input(literal), Input(data), Input(In(data)),
                           Input{data.data(), data.size()}, Input{data.data(), 22}, Input{data.begin(), data.end()}}) {
        assert(in.size() == plain.size());
        assert(brotli::compress(in) == packed);
    }
    assert(brotli::compress("plain text, plain text") == packed && brotli::compress({data.data(), data.size()}) == packed);
    assert(brotli::compress({}) == rawCompress({}, 11, 22));
    const std::string packedText(brotli::asText(packed));
    const Bytes back = brotli::orThrow(brotli::decompress(packedText, 100));
    assert(std::string(brotli::asText(back)) == plain && brotli::asText(Bytes()).empty());

    const std::string zeros("a\0b", 3); // a NUL inside is data
    assert(Input(zeros).size() == 3 && Input(std::string()).empty() && Input().empty());
    const struct {
        char text[3], after[2];
    } noNul = {{'a', 'b', 'c'}, {'d', '\0'}};
    assert(Input(noNul.text).size() == 3); // not read past its end
    assert(Input("a\0b").size() == 3 && Input("").empty()); // only the NUL at the end is not data
    static_assert(!std::is_constructible_v<Input, const char*> && !std::is_constructible_v<Input, char*>);
    static_assert(!std::is_constructible_v<Input, char (&)[8]> && std::is_constructible_v<Input, const char (&)[8]>);
    static_assert(!std::is_constructible_v<Input, std::vector<int>> && !std::is_constructible_v<Input, int>);
}

} // namespace

int main()
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif

    const std::vector<Bytes> inputs = {
        {},                  // empty: data() may be NULL
        {0x00},              // one byte
        bytes("hello"),      //
        Bytes(4000, 'x'),    // a run
        noise(1000, 1),      // does not compress
        text(3000, 3),       //
        text(150000, 4),     // several input blocks (at most 2^18 bytes each, 2^14 at low quality)
        noise(70000, 5),     // over one 64 KB block
    };
    testOptions(inputs[5]);
    testCompress(inputs);
    std::printf("compress same as C API: %d cases\n", compared);
    testStreams(inputs);
    testDecompress(makeStreams(inputs));
    testDecompressorFinish();
    testMemory();
    testErrors();
    testText();
    assert(alive.empty());
    std::printf("all same as C API: %d cases (%d errors)\n", compared, errors);
    std::puts("all tests passed");
}
