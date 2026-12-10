// Streaming LZ4 block decoder for the small compressed rectangles of the stream protocol ('Z' messages).
// Input arrives a few bytes at a time and the output buffer doubles as the match window, so the whole
// decoder needs no memory besides the caller's output buffer. No Arduino dependencies: tested natively.
#pragma once
#include <stddef.h>
#include <stdint.h>

class Lz4Stream {
 public:
  // Decode into out[0..expected). The block must produce exactly `expected` bytes.
  void begin(uint8_t* out, size_t expected) {
    out_ = out;
    expected_ = expected;
    produced_ = 0;
    state_ = State::Token;
  }

  // Feed one input byte. False means the block is malformed; the decoder must be begun again.
  bool feed(uint8_t b) {
    switch (state_) {
      case State::Token:
        literals_ = b >> 4;
        match_ = b & 15;
        if (literals_ == 15) state_ = State::LiteralLength;
        else state_ = literals_ ? State::Literals : State::OffsetLow;
        return true;
      case State::LiteralLength:
        literals_ += b;
        if (b != 255) state_ = literals_ ? State::Literals : State::OffsetLow;
        return literals_ <= expected_;
      case State::Literals:
        if (produced_ >= expected_) return false;
        out_[produced_++] = b;
        if (--literals_ == 0) state_ = State::OffsetLow;
        return true;
      case State::OffsetLow:
        offset_ = b;
        state_ = State::OffsetHigh;
        return true;
      case State::OffsetHigh:
        offset_ |= static_cast<uint16_t>(b) << 8;
        if (offset_ == 0 || offset_ > produced_) return false;
        if (match_ == 15) {
          state_ = State::MatchLength;
          return true;
        }
        return copyMatch();
      case State::MatchLength:
        match_ += b;
        if (b != 255) return copyMatch();
        return match_ <= expected_;
    }
    return false;
  }

  // True once the input ended where a block may end (after a sequence's literals) with all output produced.
  bool complete() const { return state_ == State::OffsetLow && produced_ == expected_; }

 private:
  enum class State : uint8_t { Token, LiteralLength, Literals, OffsetLow, OffsetHigh, MatchLength };

  bool copyMatch() {
    const size_t length = static_cast<size_t>(match_) + 4;
    if (produced_ + length > expected_) return false;
    for (size_t i = 0; i < length; i++, produced_++) out_[produced_] = out_[produced_ - offset_];   // may overlap
    state_ = State::Token;
    return true;
  }

  uint8_t* out_ = nullptr;
  size_t expected_ = 0;
  size_t produced_ = 0;
  uint32_t literals_ = 0;
  uint32_t match_ = 0;
  uint16_t offset_ = 0;
  State state_ = State::Token;
};
