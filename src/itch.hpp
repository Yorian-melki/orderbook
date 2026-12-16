#ifndef ITCH_HPP
#define ITCH_HPP

// NASDAQ TotalView-ITCH 5.0 decoder and encoder.
//
// Wire format (spec "Nasdaq TotalView-ITCH 5.0"): every message starts with
//   Message Type (1 byte, ASCII) | Stock Locate (2) | Tracking Number (2) |
//   Timestamp (6, nanoseconds since midnight)
// All integers are big-endian. Prices are 4-implied-decimal unsigned 32-bit.
// The daily BinaryFILE distributed by NASDAQ (and MoldUDP64 payloads) frame
// each message with a 2-byte big-endian length prefix; parse_stream() reads
// that framing.
//
// Fully decoded: S, R, A, F, E, C, X, D, U, P (the messages that build an
// order book and the context around it). Every other 5.0 message type is
// recognised by its fixed length, length-checked and skipped.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace orderbook::itch {

// ---------------------------------------------------------------- big-endian
inline std::uint16_t be16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}
inline std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
           (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
}
inline std::uint64_t be48(const std::uint8_t* p) {
    return (std::uint64_t{be16(p)} << 32) | be32(p + 2);
}
inline std::uint64_t be64(const std::uint8_t* p) {
    return (std::uint64_t{be32(p)} << 32) | be32(p + 4);
}
inline void put16(std::uint8_t* p, std::uint16_t v) { p[0] = std::uint8_t(v >> 8); p[1] = std::uint8_t(v); }
inline void put32(std::uint8_t* p, std::uint32_t v) {
    p[0] = std::uint8_t(v >> 24); p[1] = std::uint8_t(v >> 16); p[2] = std::uint8_t(v >> 8); p[3] = std::uint8_t(v);
}
inline void put48(std::uint8_t* p, std::uint64_t v) { put16(p, std::uint16_t(v >> 32)); put32(p + 2, std::uint32_t(v)); }
inline void put64(std::uint8_t* p, std::uint64_t v) { put32(p, std::uint32_t(v >> 32)); put32(p + 4, std::uint32_t(v)); }

// --------------------------------------------------------- message lengths
// Total length of each ITCH 5.0 message including the type byte; 0 = unknown.
constexpr std::size_t message_length(char type) {
    switch (type) {
        case 'S': return 12;  // System Event
        case 'R': return 39;  // Stock Directory
        case 'H': return 25;  // Stock Trading Action
        case 'Y': return 20;  // Reg SHO Restriction
        case 'L': return 26;  // Market Participant Position
        case 'V': return 35;  // MWCB Decline Level
        case 'W': return 12;  // MWCB Status
        case 'K': return 28;  // IPO Quoting Period Update
        case 'J': return 35;  // LULD Auction Collar
        case 'h': return 21;  // Operational Halt
        case 'A': return 36;  // Add Order (no MPID)
        case 'F': return 40;  // Add Order with MPID
        case 'E': return 31;  // Order Executed
        case 'C': return 36;  // Order Executed With Price
        case 'X': return 23;  // Order Cancel (partial)
        case 'D': return 19;  // Order Delete
        case 'U': return 35;  // Order Replace
        case 'P': return 44;  // Trade (non-cross)
        case 'Q': return 40;  // Cross Trade
        case 'B': return 19;  // Broken Trade
        case 'I': return 50;  // NOII
        case 'N': return 20;  // Retail Price Improvement Indicator
        case 'O': return 48;  // Direct Listing with Capital Raise
        default:  return 0;
    }
}

// ---------------------------------------------------------------- messages
struct Header {
    char type;
    std::uint16_t locate;
    std::uint16_t tracking;
    std::uint64_t timestamp;  // ns since midnight
};
struct SystemEvent     { Header h; char event_code; };
struct StockDirectory  { Header h; char stock[8]; char market_category; std::uint32_t round_lot_size; };
struct AddOrder        { Header h; std::uint64_t ref; char side; std::uint32_t shares; char stock[8];
                         std::uint32_t price; char mpid[4]; bool has_mpid; };
struct OrderExecuted   { Header h; std::uint64_t ref; std::uint32_t shares; std::uint64_t match;
                         bool with_price; char printable; std::uint32_t price; };
struct OrderCancel     { Header h; std::uint64_t ref; std::uint32_t shares; };
struct OrderDelete     { Header h; std::uint64_t ref; };
struct OrderReplace    { Header h; std::uint64_t orig_ref; std::uint64_t new_ref; std::uint32_t shares;
                         std::uint32_t price; };
struct Trade           { Header h; std::uint64_t ref; char side; std::uint32_t shares; char stock[8];
                         std::uint32_t price; std::uint64_t match; };

inline Header decode_header(const std::uint8_t* p) {
    return Header{static_cast<char>(p[0]), be16(p + 1), be16(p + 3), be48(p + 5)};
}

// Handler with no-op defaults: derive and override what you need (static
// dispatch, no virtual calls).
struct NullHandler {
    void on_system_event(const SystemEvent&) {}
    void on_stock_directory(const StockDirectory&) {}
    void on_add(const AddOrder&) {}
    void on_executed(const OrderExecuted&) {}
    void on_cancel(const OrderCancel&) {}
    void on_delete(const OrderDelete&) {}
    void on_replace(const OrderReplace&) {}
    void on_trade(const Trade&) {}
    void on_other(const Header&) {}
};

enum class ParseStatus { Ok, Unknown, BadLength };

// Decode ONE message of exactly `len` bytes (no length prefix).
template <typename Handler>
ParseStatus parse_message(const std::uint8_t* p, std::size_t len, Handler& h) {
    if (len == 0) return ParseStatus::BadLength;
    const char type = static_cast<char>(p[0]);
    const std::size_t expect = message_length(type);
    if (expect == 0) return ParseStatus::Unknown;
    if (len != expect) return ParseStatus::BadLength;
    const Header hd = decode_header(p);
    switch (type) {
        case 'S': h.on_system_event(SystemEvent{hd, static_cast<char>(p[11])}); break;
        case 'R': {
            StockDirectory m{hd, {}, static_cast<char>(p[19]), be32(p + 21)};
            std::memcpy(m.stock, p + 11, 8);
            h.on_stock_directory(m);
            break;
        }
        case 'A':
        case 'F': {
            AddOrder m{hd, be64(p + 11), static_cast<char>(p[19]), be32(p + 20), {}, be32(p + 32), {}, type == 'F'};
            std::memcpy(m.stock, p + 24, 8);
            if (m.has_mpid) std::memcpy(m.mpid, p + 36, 4);
            h.on_add(m);
            break;
        }
        case 'E':
            h.on_executed(OrderExecuted{hd, be64(p + 11), be32(p + 19), be64(p + 23), false, 'Y', 0});
            break;
        case 'C':
            h.on_executed(OrderExecuted{hd, be64(p + 11), be32(p + 19), be64(p + 23), true,
                                        static_cast<char>(p[31]), be32(p + 32)});
            break;
        case 'X': h.on_cancel(OrderCancel{hd, be64(p + 11), be32(p + 19)}); break;
        case 'D': h.on_delete(OrderDelete{hd, be64(p + 11)}); break;
        case 'U': h.on_replace(OrderReplace{hd, be64(p + 11), be64(p + 19), be32(p + 27), be32(p + 31)}); break;
        case 'P': {
            Trade m{hd, be64(p + 11), static_cast<char>(p[19]), be32(p + 20), {}, be32(p + 32), be64(p + 36)};
            std::memcpy(m.stock, p + 24, 8);
            h.on_trade(m);
            break;
        }
        default: h.on_other(hd); break;
    }
    return ParseStatus::Ok;
}

struct StreamStats {
    std::uint64_t messages = 0;   // decoded OK
    std::uint64_t unknown = 0;    // unknown type, skipped using the prefix
    std::uint64_t bad_length = 0; // prefix disagrees with the type's length
    std::size_t bytes_consumed = 0;
    bool truncated = false;       // stream ended mid-message
};

// Walk a buffer of [len16][message] frames (BinaryFILE / MoldUDP64 payload).
// Never reads past `size`; a malformed frame is counted and skipped.
template <typename Handler>
StreamStats parse_stream(const std::uint8_t* buf, std::size_t size, Handler& h) {
    StreamStats st;
    std::size_t off = 0;
    while (off + 2 <= size) {
        const std::size_t len = be16(buf + off);
        if (off + 2 + len > size) { st.truncated = true; break; }
        switch (parse_message(buf + off + 2, len, h)) {
            case ParseStatus::Ok: ++st.messages; break;
            case ParseStatus::Unknown: ++st.unknown; break;
            case ParseStatus::BadLength: ++st.bad_length; break;
        }
        off += 2 + len;
    }
    if (off < size && !st.truncated) st.truncated = true;
    st.bytes_consumed = off;
    return st;
}

// Incremental framing for a byte stream that arrives in arbitrary chunks
// (a pipe from gunzip, a socket, a file read in blocks). Calls
// `f(const uint8_t* msg, size_t len)` once per complete [len16][msg] frame, in
// order. Frames inside one chunk are passed zero-copy; only a frame that
// straddles two chunks is copied (into a 65,537-byte carry buffer).
// pending() > 0 after the last feed() means the stream ended mid-frame.
template <typename F>
class FrameSplitter {
public:
    explicit FrameSplitter(F& f) : f_(f), carry_(2 + 65535) {}

    void feed(const std::uint8_t* buf, std::size_t n) {
        std::size_t off = 0;
        while (carry_n_ > 0 && off < n) {   // finish the frame left over from the last chunk
            const std::size_t need = carry_n_ < 2 ? 2 : 2 + be16(carry_.data());
            if (carry_n_ < need) {
                const std::size_t take = need - carry_n_ < n - off ? need - carry_n_ : n - off;
                std::memcpy(carry_.data() + carry_n_, buf + off, take);
                carry_n_ += take;
                off += take;
            }
            // `need` may grow once the 2 length bytes are in: recompute before deciding
            if (carry_n_ >= 2 && carry_n_ == 2 + std::size_t{be16(carry_.data())}) {
                f_(carry_.data() + 2, carry_n_ - 2);
                ++frames_;
                carry_n_ = 0;
            }
        }
        while (carry_n_ == 0 && off + 2 <= n) {
            const std::size_t len = be16(buf + off);
            if (off + 2 + len > n) break;
            f_(buf + off + 2, len);
            ++frames_;
            off += 2 + len;
        }
        if (carry_n_ == 0 && off < n) {      // 1 byte, or an incomplete frame: keep it
            std::memcpy(carry_.data(), buf + off, n - off);
            carry_n_ = n - off;
        }
    }
    std::size_t pending() const { return carry_n_; }
    std::uint64_t frames() const { return frames_; }

private:
    F& f_;
    std::vector<std::uint8_t> carry_;
    std::size_t carry_n_ = 0;
    std::uint64_t frames_ = 0;
};

// ---------------------------------------------------------------- encoders
// Each writes one message (no length prefix) into `p` and returns its length.
// Used by the synthetic generator and the tests.
inline std::size_t write_header(std::uint8_t* p, char type, std::uint16_t locate, std::uint64_t ts,
                                std::uint16_t tracking = 0) {
    p[0] = static_cast<std::uint8_t>(type);
    put16(p + 1, locate);
    put16(p + 3, tracking);
    put48(p + 5, ts);
    return 11;
}
inline std::size_t write_system_event(std::uint8_t* p, std::uint64_t ts, char code) {
    write_header(p, 'S', 0, ts);
    p[11] = static_cast<std::uint8_t>(code);
    return 12;
}
inline void pad_stock(std::uint8_t* dst, const char* sym) {
    std::memset(dst, ' ', 8);
    for (int i = 0; i < 8 && sym[i]; ++i) dst[i] = static_cast<std::uint8_t>(sym[i]);
}
inline std::size_t write_stock_directory(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                         const char* sym) {
    std::memset(p, 0, 39);
    write_header(p, 'R', locate, ts);
    pad_stock(p + 11, sym);
    p[19] = 'Q';               // market category: NASDAQ Global Select
    p[20] = 'N';               // financial status: normal
    put32(p + 21, 100);        // round lot size
    p[25] = 'N';               // round lots only
    p[26] = 'C';               // issue classification: common stock
    p[27] = 'Z'; p[28] = ' ';  // issue sub-type
    p[29] = 'P';               // authenticity: live/production
    p[30] = 'N'; p[31] = 'N'; p[32] = '1'; p[33] = 'N';
    put32(p + 34, 0);
    p[38] = 'N';
    return 39;
}
inline std::size_t write_add(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                             char side, std::uint32_t shares, const char* sym, std::uint32_t price,
                             const char* mpid = nullptr) {
    write_header(p, mpid ? 'F' : 'A', locate, ts);
    put64(p + 11, ref);
    p[19] = static_cast<std::uint8_t>(side);
    put32(p + 20, shares);
    pad_stock(p + 24, sym);
    put32(p + 32, price);
    if (!mpid) return 36;
    std::memcpy(p + 36, mpid, 4);
    return 40;
}
inline std::size_t write_executed(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                                  std::uint32_t shares, std::uint64_t match) {
    write_header(p, 'E', locate, ts);
    put64(p + 11, ref);
    put32(p + 19, shares);
    put64(p + 23, match);
    return 31;
}
inline std::size_t write_executed_with_price(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts,
                                             std::uint64_t ref, std::uint32_t shares, std::uint64_t match,
                                             std::uint32_t price) {
    write_header(p, 'C', locate, ts);
    put64(p + 11, ref);
    put32(p + 19, shares);
    put64(p + 23, match);
    p[31] = 'Y';
    put32(p + 32, price);
    return 36;
}
inline std::size_t write_cancel(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts, std::uint64_t ref,
                                std::uint32_t shares) {
    write_header(p, 'X', locate, ts);
    put64(p + 11, ref);
    put32(p + 19, shares);
    return 23;
}
inline std::size_t write_delete(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts, std::uint64_t ref) {
    write_header(p, 'D', locate, ts);
    put64(p + 11, ref);
    return 19;
}
inline std::size_t write_replace(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts, std::uint64_t orig,
                                 std::uint64_t neu, std::uint32_t shares, std::uint32_t price) {
    write_header(p, 'U', locate, ts);
    put64(p + 11, orig);
    put64(p + 19, neu);
    put32(p + 27, shares);
    put32(p + 31, price);
    return 35;
}
inline std::size_t write_trade(std::uint8_t* p, std::uint16_t locate, std::uint64_t ts, char side,
                               std::uint32_t shares, const char* sym, std::uint32_t price, std::uint64_t match) {
    write_header(p, 'P', locate, ts);
    put64(p + 11, 0);  // order ref 0: non-displayed order
    p[19] = static_cast<std::uint8_t>(side);
    put32(p + 20, shares);
    pad_stock(p + 24, sym);
    put32(p + 32, price);
    put64(p + 36, match);
    return 44;
}

} // namespace orderbook::itch

#endif // ITCH_HPP
