#ifdef _WIN32
#include <windows.h> // its min/max macros (no NOMINMAX here) must not break the header
#endif
#include <brotli.hpp>

int main()
{
    const brotli::Bytes data(1000, 'x');
    const auto packed = brotli::compress(data);
    if (!packed)
        return 1;
    const auto back = brotli::decompress(*packed, data.size());
    return back && *back == data ? 0 : 1;
}
