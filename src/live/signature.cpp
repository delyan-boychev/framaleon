// SPDX-License-Identifier: GPL-3.0-or-later
// The curve's arithmetic follows TweetNaCl (public domain, tweetnacl.cr.yp.to): short, and fast enough for one small file.
// It only checks signatures, so nothing here is secret and its timing does not matter.
#include "live/signature.h"
#include <algorithm>
#include <bit>
#include <cstddef>
#include <optional>
#include <vector>

namespace framaleon::live {

namespace {

// SHA-512's constants. SHA-256 uses the upper halves of the first ones.
constexpr uint64_t kRounds[80] = {
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc, 0x3956c25bf348b538, 0x59f111f1b605d019,
    0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242, 0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2,
    0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235, 0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3,
    0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65, 0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5,
    0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
    0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df,
    0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b, 0xa2bfe8a14cf10364, 0xa81a664bbc423001,
    0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218, 0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8,
    0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb,
    0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b, 0xca273eceea26619c, 0xd186b8c721c0c207,
    0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba, 0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b,
    0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc, 0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a,
    0x5fcb6fab3ad6faec, 0x6c44198c4a475817,
};
constexpr std::array<uint64_t, 8> kStart = {
    0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
    0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179,
};

template <class Word>
Word readWord(const uint8_t* data) {
    Word word = 0;
    for (size_t i = 0; i < sizeof(Word); i++) word = Word(word << 8 | data[i]);
    return word;
}

struct Turns {
    int a[3], e[3], early[3], late[3];   // the last one of early and late is a shift
};
constexpr Turns kTurns256 = {{2, 13, 22}, {6, 11, 25}, {7, 18, 3}, {17, 19, 10}};
constexpr Turns kTurns512 = {{28, 34, 39}, {14, 18, 41}, {1, 8, 7}, {19, 61, 6}};

// SHA-256 and SHA-512 differ only in the word, the number of rounds and the turns.
template <class Word, int kCount>
void hashBlock(std::array<Word, 8>& state, const uint8_t* data, const Turns& turns) {
    const auto turned = [](Word x, const int (&by)[3]) { return Word(std::rotr(x, by[0]) ^ std::rotr(x, by[1]) ^ std::rotr(x, by[2])); };
    const auto mixed = [](Word x, const int (&by)[3]) { return Word(std::rotr(x, by[0]) ^ std::rotr(x, by[1]) ^ (x >> by[2])); };
    Word w[kCount];
    for (int i = 0; i < 16; i++) w[i] = readWord<Word>(data + size_t(i) * sizeof(Word));
    for (int i = 16; i < kCount; i++) w[i] = w[i - 16] + mixed(w[i - 15], turns.early) + w[i - 7] + mixed(w[i - 2], turns.late);
    auto [a, b, c, d, e, f, g, h] = state;
    for (int i = 0; i < kCount; i++) {
        const Word one = h + turned(e, turns.e) + ((e & f) ^ (~e & g)) + Word(kRounds[i] >> (64 - 8 * sizeof(Word))) + w[i];
        const Word two = turned(a, turns.a) + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + one;
        d = c;
        c = b;
        b = a;
        a = one + two;
    }
    const Word add[8] = {a, b, c, d, e, f, g, h};
    for (int i = 0; i < 8; i++) state[size_t(i)] += add[i];
}

std::array<uint8_t, 64> sha512(std::vector<uint8_t> data) {
    const uint64_t bits = uint64_t(data.size()) * 8;
    data.push_back(0x80);
    while (data.size() % 128 != 112) data.push_back(0);
    data.insert(data.end(), 8, 0);   // the length has 16 bytes, of which 8 are enough
    for (int i = 7; i >= 0; i--) data.push_back(uint8_t(bits >> (8 * i)));
    std::array<uint64_t, 8> state = kStart;
    for (size_t at = 0; at < data.size(); at += 128) hashBlock<uint64_t, 80>(state, data.data() + at, kTurns512);
    std::array<uint8_t, 64> out;
    for (size_t i = 0; i < 64; i++) out[i] = uint8_t(state[i / 8] >> (56 - 8 * (i % 8)));
    return out;
}

// A number modulo 2^255 - 19, in 16 parts of 16 bits, which may be larger or negative in between.
struct Field {
    int64_t part[16] = {};
};
constexpr Field kZero{}, kOne{{1}};
constexpr Field kD{{
    0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203}};
constexpr Field kD2{{
    0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406}};
constexpr Field kBaseX{{
    0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169}};
constexpr Field kBaseY{{
    0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666}};
constexpr Field kRootOfMinusOne{{
    0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83}};

Field operator+(const Field& a, const Field& b) {
    Field out;
    for (int i = 0; i < 16; i++) out.part[i] = a.part[i] + b.part[i];
    return out;
}

Field operator-(const Field& a, const Field& b) {
    Field out;
    for (int i = 0; i < 16; i++) out.part[i] = a.part[i] - b.part[i];
    return out;
}

void carry(Field& a) {
    for (int i = 0; i < 16; i++) {
        const int64_t over = a.part[i] >> 16;
        a.part[i] -= over * 65536;
        if (i < 15) a.part[i + 1] += over;
        else a.part[0] += 38 * over;
    }
}

Field operator*(const Field& a, const Field& b) {
    int64_t wide[31] = {};
    for (int i = 0; i < 16; i++) {
        for (int j = 0; j < 16; j++) wide[i + j] += a.part[i] * b.part[j];
    }
    Field out;
    for (int i = 0; i < 16; i++) out.part[i] = wide[i] + (i < 15 ? 38 * wide[i + 16] : 0);
    carry(out);
    carry(out);
    return out;
}

using Bytes = std::array<uint8_t, 32>;

Bytes packed(Field a) {
    for (int i = 0; i < 3; i++) carry(a);
    for (int round = 0; round < 2; round++) {   // minus the prime, when it is not smaller
        Field less;
        less.part[0] = a.part[0] - 0xffed;
        for (int i = 1; i < 16; i++) {
            less.part[i] = a.part[i] - (i < 15 ? 0xffff : 0x7fff) - ((less.part[i - 1] >> 16) & 1);
            less.part[i - 1] &= 0xffff;
        }
        const bool smaller = (less.part[15] >> 16) & 1;
        less.part[15] &= 0xffff;
        if (!smaller) a = less;
    }
    Bytes out;
    for (size_t i = 0; i < 32; i++) out[i] = uint8_t(a.part[i / 2] >> (8 * (i % 2)));
    return out;
}

Field unpacked(const Bytes& bytes) {
    Field out;
    for (size_t i = 0; i < 16; i++) out.part[i] = bytes[2 * i] + (int64_t(bytes[2 * i + 1]) << 8);
    out.part[15] &= 0x7fff;
    return out;
}

bool same(const Field& a, const Field& b) { return packed(a) == packed(b); }
bool odd(const Field& a) { return packed(a)[0] & 1; }

// a^(2^bits - below), for the two powers that are needed.
Field power(const Field& a, int bits, int below) {
    const auto set = [&](int bit) { return bit > 7 || ((256 - below) >> bit & 1); };
    Field out = kOne;
    for (int bit = bits - 1; bit >= 0; bit--) {
        out = out * out;
        if (set(bit)) out = out * a;
    }
    return out;
}

struct Point {
    Field x, y, z, t;
};

Point operator+(const Point& p, const Point& q) {
    const Field a = (p.y - p.x) * (q.y - q.x), b = (p.x + p.y) * (q.x + q.y);
    const Field c = p.t * q.t * kD2, d = p.z * q.z + p.z * q.z;
    const Field e = b - a, f = d - c, g = d + c, h = b + a;
    return {e * f, h * g, g * f, e * h};
}

Point times(Point p, const Bytes& number) {
    Point out{kZero, kOne, kOne, kZero};
    for (size_t bit = 0; bit < 256; bit++) {
        if (number[bit / 8] >> (bit % 8) & 1) out = out + p;
        p = p + p;
    }
    return out;
}

Bytes packed(const Point& p) {
    const Field inverse = power(p.z, 255, 21);
    Bytes out = packed(p.y * inverse);
    out[31] ^= uint8_t(odd(p.x * inverse) << 7);
    return out;
}

// The point with the opposite x, or nothing when the bytes are no point.
std::optional<Point> negative(const Bytes& bytes) {
    const Field y = unpacked(bytes), y2 = y * y;
    const Field above = y2 - kOne, below = kOne + y2 * kD;
    const Field below3 = below * below * below, below7 = below3 * below3 * below;
    Field x = above * below3 * power(above * below7, 252, 3);
    if (!same(x * x * below, above)) x = x * kRootOfMinusOne;
    if (!same(x * x * below, above)) return std::nullopt;
    if (odd(x) == bool(bytes[31] >> 7)) x = kZero - x;
    return Point{x, y, kOne, x * y};
}

// The number of points that the base point reaches, 2^252 + 27742317777372353535851937790883648493, the lowest byte first.
constexpr Bytes kOrder = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
                          0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10};

bool belowOrder(const Bytes& number) {
    return std::lexicographical_compare(number.rbegin(), number.rend(), kOrder.rbegin(), kOrder.rend());
}

// The remainder after a division by the order, bit by bit.
Bytes reduced(const std::array<uint8_t, 64>& number) {
    Bytes out{};
    for (int bit = 511; bit >= 0; bit--) {
        int over = number[size_t(bit) / 8] >> (bit % 8) & 1;
        for (uint8_t& byte : out) {
            const int twice = byte * 2 + over;
            byte = uint8_t(twice);
            over = twice >> 8;
        }
        if (belowOrder(out)) continue;
        int borrow = 0;
        for (size_t i = 0; i < 32; i++) {
            const int less = out[i] - kOrder[i] - borrow;
            out[i] = uint8_t(less);
            borrow = less < 0;
        }
    }
    return out;
}

template <size_t kSize>
std::optional<std::array<uint8_t, kSize>> fromHex(std::string_view text) {
    constexpr std::string_view digits = "0123456789abcdef";
    if (text.size() != 2 * kSize || text.find_first_not_of(digits) != std::string_view::npos) return std::nullopt;
    std::array<uint8_t, kSize> out;
    for (size_t i = 0; i < kSize; i++) out[i] = uint8_t(digits.find(text[2 * i]) << 4 | digits.find(text[2 * i + 1]));
    return out;
}

} // namespace

std::array<uint32_t, 8> Sha256::initial() {
    std::array<uint32_t, 8> out;
    std::ranges::transform(kStart, out.begin(), [](uint64_t word) { return uint32_t(word >> 32); });
    return out;
}

void Sha256::block(const uint8_t* data) { hashBlock<uint32_t, 64>(state_, data, kTurns256); }

void Sha256::add(std::span<const uint8_t> data) {
    while (!data.empty()) {
        const size_t used = bytes_ % 64, now = std::min(data.size(), 64 - used);
        if (now == 64) {
            block(data.data());
        } else {
            std::ranges::copy(data.first(now), rest_.begin() + std::ptrdiff_t(used));
            if (used + now == 64) block(rest_.data());
        }
        bytes_ += now;
        data = data.subspan(now);
    }
}

std::string Sha256::hex() {
    const uint64_t bits = bytes_ * 8;
    std::vector<uint8_t> end = {0x80};
    while ((bytes_ + end.size()) % 64 != 56) end.push_back(0);
    for (int i = 7; i >= 0; i--) end.push_back(uint8_t(bits >> (8 * i)));
    add(end);
    std::string out;
    for (const uint32_t word : state_) {
        for (int shift = 28; shift >= 0; shift -= 4) out += "0123456789abcdef"[word >> shift & 15];
    }
    return out;
}

bool signedBy(std::string_view publicKey, std::string_view text, std::string_view signature) {
    const std::optional<Bytes> key = fromHex<32>(publicKey);
    const auto both = fromHex<64>(signature);
    if (!key || !both) return false;
    Bytes point, number;
    std::copy_n(both->begin(), 32, point.begin());
    std::copy_n(both->begin() + 32, 32, number.begin());
    const std::optional<Point> minusKey = negative(*key);
    if (!minusKey || !belowOrder(number)) return false;
    std::vector<uint8_t> hashed(point.begin(), point.end());
    hashed.insert(hashed.end(), key->begin(), key->end());
    hashed.insert(hashed.end(), text.begin(), text.end());
    const Point base{kBaseX, kBaseY, kOne, kBaseX * kBaseY};
    return packed(times(*minusKey, reduced(sha512(std::move(hashed)))) + times(base, number)) == point;
}

} // namespace framaleon::live
