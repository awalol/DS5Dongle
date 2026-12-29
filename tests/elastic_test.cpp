#include <cassert>
#include "../src/elastic.cpp"

int main() {
    constexpr int16_t levels[] = {-32768, -1, 0, 1, 32767};
    for (auto a : levels) {
        for (auto b : levels) {
            for (int frac = 0; frac < 65536; ++frac) {
                Elastic<1, 8> buffer{};
                const int16_t input[] = {a, b, 0, 0};
                buffer.push(input, 4);
                buffer.rd = static_cast<uint64_t>(frac) << 16;
                int16_t result;
                assert(buffer.pull(&result, 1));
                // Interpolate in 64 bits. A negative half step rounds down.
                const int64_t weighted = int64_t(a) * (65536 - frac) + int64_t(b) * frac;
                assert(result == (weighted >> 16));
            }
        }
    }
}
