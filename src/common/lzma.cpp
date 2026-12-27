#include "common/lzma.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

namespace fcip {

namespace {

// the engine's own byte, the settings, the dictionary's size, the file's in 8 bytes, then the stream, whose first byte
// is always 0
constexpr size_t kSettings = 1;
constexpr size_t kStream = 15;
constexpr uint8_t kUsedSettings = 0x5D;  // every file has these: 3 bits of the last byte, 2 of the place

constexpr uint32_t kPlaces = 4;
constexpr uint32_t kStates = 12;
constexpr uint32_t kFirstMatchState = 7;  // below it the last thing read was a plain byte
constexpr uint32_t kEndMark = 0xFFFFFFFF;

// the chance of a 0 bit, out of 2048
struct Chance {
    uint16_t zero = 1024;
};

class Reader {
public:
    explicit Reader(std::span<const uint8_t> in) : in_(in) {
        for (int i = 0; i < 4; i++) code_ = code_ << 8 | Next();
    }

    uint32_t Bit(Chance& chance) {
        Refill();
        uint32_t split = (range_ >> 11) * chance.zero;
        if (code_ < split) {
            range_ = split;
            chance.zero += (2048 - chance.zero) >> 5;
            return 0;
        }
        range_ -= split;
        code_ -= split;
        chance.zero -= chance.zero >> 5;
        return 1;
    }

    uint32_t EvenBits(uint32_t count) {
        uint32_t value = 0;
        while (count--) {
            Refill();
            range_ >>= 1;
            uint32_t bit = code_ >= range_;
            code_ -= bit * range_;
            value = value << 1 | bit;
        }
        return value;
    }

    // highest bit first, each with a chance picked by the ones before it
    uint32_t Tree(Chance* chances, uint32_t bits) {
        uint32_t node = 1;
        for (uint32_t i = 0; i < bits; i++) node = node << 1 | Bit(chances[node]);
        return node - (1u << bits);
    }

    uint32_t LowFirstTree(Chance* chances, uint32_t bits) {
        uint32_t node = 1;
        uint32_t value = 0;
        for (uint32_t i = 0; i < bits; i++) {
            uint32_t bit = Bit(chances[node]);
            node = node << 1 | bit;
            value |= bit << i;
        }
        return value;
    }

private:
    uint8_t Next() { return at_ < in_.size() ? in_[at_++] : 0; }

    void Refill() {
        if (range_ >> 24) return;
        range_ <<= 8;
        code_ = code_ << 8 | Next();
    }

    std::span<const uint8_t> in_;
    size_t at_ = 0;
    uint32_t range_ = ~0u;
    uint32_t code_ = 0;
};

struct Length {
    Chance above_low;
    Chance above_middle;
    Chance low[kPlaces][8];
    Chance middle[kPlaces][8];
    Chance high[256];

    uint32_t Read(Reader& in, uint32_t place) {
        if (!in.Bit(above_low)) return 2 + in.Tree(low[place], 3);
        if (!in.Bit(above_middle)) return 10 + in.Tree(middle[place], 3);
        return 18 + in.Tree(high, 8);
    }
};

class Decoder {
public:
    Decoder(std::span<const uint8_t> in, size_t size) : in_(in), size_(size) { out_.reserve(size); }

    std::vector<uint8_t> Run() {
        while (out_.size() < size_) {
            uint32_t place = out_.size() % kPlaces;
            if (!in_.Bit(match_[state_][place])) {
                ReadByte();
                continue;
            }
            uint32_t length = ReadMatch(place);
            if (last_[0] == kEndMark) break;
            if (last_[0] >= out_.size()) return {};
            Copy(length);
        }
        out_.resize(size_);
        return std::move(out_);
    }

private:
    void ReadByte() {
        Chance* chances = byte_[out_.empty() ? 0 : out_.back() >> 5];
        uint32_t node = 1;
        if (state_ >= kFirstMatchState) {
            // the byte the last match would have gone on with picks the chances until one bit differs
            uint32_t guess = out_[out_.size() - last_[0] - 1];
            while (node < 0x100) {
                uint32_t expected = guess >> 7 & 1;
                guess <<= 1;
                uint32_t bit = in_.Bit(chances[(1 + expected) * 0x100 + node]);
                node = node << 1 | bit;
                if (bit != expected) break;
            }
        }
        while (node < 0x100) node = node << 1 | in_.Bit(chances[node]);
        out_.push_back(uint8_t(node));
        if (state_ < 4) state_ = 0;
        else state_ -= state_ < 10 ? 3 : 6;
    }

    // leaves its distance in last_[0]
    uint32_t ReadMatch(uint32_t place) {
        bool after_byte = state_ < kFirstMatchState;
        if (!in_.Bit(repeat_[state_])) {
            std::rotate(last_, last_ + 3, std::end(last_));
            uint32_t length = new_length_.Read(in_, place);
            last_[0] = ReadDistance(length);
            state_ = after_byte ? 7 : 10;
            return length;
        }
        if (!in_.Bit(older_[state_])) {
            if (!in_.Bit(longer_[state_][place])) {
                state_ = after_byte ? 9 : 11;
                return 1;
            }
        } else {
            int which = 1;
            if (in_.Bit(third_[state_])) which = 2 + int(in_.Bit(fourth_[state_]));
            std::rotate(last_, last_ + which, last_ + which + 1);
        }
        state_ = after_byte ? 8 : 11;
        return repeat_length_.Read(in_, place);
    }

    uint32_t ReadDistance(uint32_t length) {
        uint32_t slot = in_.Tree(slot_[std::min(length - 2, 3u)], 6);
        if (slot < 4) return slot;
        uint32_t bits = slot / 2 - 1;
        uint32_t base = (2 | (slot & 1)) << bits;
        if (slot < 14) return base + in_.LowFirstTree(&near_[base - slot], bits);
        base += in_.EvenBits(bits - 4) << 4;
        return base + in_.LowFirstTree(far_, 4);
    }

    void Copy(uint32_t length) {
        size_t from = out_.size() - last_[0] - 1;
        for (; length && out_.size() < size_; length--) out_.push_back(uint8_t(out_[from++]));
    }

    Reader in_;
    size_t size_;
    std::vector<uint8_t> out_;
    uint32_t state_ = 0;
    uint32_t last_[4] = {};  // the last distances, less one
    Chance match_[kStates][kPlaces];
    Chance repeat_[kStates];
    Chance older_[kStates];
    Chance third_[kStates];
    Chance fourth_[kStates];
    Chance longer_[kStates][kPlaces];
    Chance byte_[8][0x300];
    Chance slot_[4][64];
    Chance near_[128];
    Chance far_[16];
    Length new_length_;
    Length repeat_length_;
};

}  // namespace

std::vector<uint8_t> Unlzma(std::span<const uint8_t> packed, size_t size) {
    if (packed.size() < kStream || packed[kSettings] != kUsedSettings) return {};
    return Decoder(packed.subspan(kStream), size).Run();
}

}  // namespace fcip
