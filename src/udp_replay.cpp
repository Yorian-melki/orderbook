// Replay an ITCH BinaryFILE as MoldUDP64 packets over UDP multicast on the
// loopback interface, receive them, and build the books.
//
//   udp_replay <file> [packets_per_s=200000] [group=239.192.0.1] [port=31001]
//
// Threads (one process):
//   sender   : packs messages into MoldUDP64 packets (<= 1400 bytes), paced,
//              records the send time of each packet sequence number
//   receiver : recvfrom() on the multicast socket, checks sequence numbers
//              (gap = lost packets), decodes ITCH, pushes BookEvents to SPSC
//   books    : pops events and applies them to the per-stock books
// Reported: packets/messages sent and received, gaps, and per-message
// wire-to-book latency (sender stamp before sendto -> book updated). The
// timer is the same global counter on every core, so cross-thread stamps
// compare directly.
//
// MoldUDP64 downstream packet: Session(10) | Sequence Number(8, of the first
// message) | Message Count(2) | { Length(2) | Message }*. Lost packets are
// detected, not recovered (no re-request server here).
#include "feed.hpp"
#include "latency.hpp"
#include "spsc_queue.hpp"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using namespace orderbook;

static constexpr std::size_t kMaxPayload = 1400;
static constexpr std::size_t kMoldHeader = 20;

static std::vector<std::uint8_t> load(const char* path) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) { std::perror(path); std::exit(1); }
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<std::uint8_t> v(static_cast<std::size_t>(n));
    if (std::fread(v.data(), 1, v.size(), f) != v.size()) { std::perror("read"); std::exit(1); }
    std::fclose(f);
    return v;
}

struct Packet { std::size_t off, len; std::uint64_t seq; std::uint16_t count; };

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <itch file> [packets_per_s] [group] [port]\n", argv[0]);
        return 2;
    }
    const double pps = argc > 2 ? std::strtod(argv[2], nullptr) : 200000;
    const char* group = argc > 3 ? argv[3] : "239.192.0.1";
    const int port = argc > 4 ? std::atoi(argv[4]) : 31001;
    std::vector<std::uint8_t> d = load(argv[1]);

    // Pre-split the file into MoldUDP64 packets (message boundaries kept).
    std::vector<Packet> pk;
    std::uint64_t seq = 1, msgs = 0;
    for (std::size_t off = 0; off + 2 <= d.size();) {
        Packet p{off, 0, seq, 0};
        while (off + 2 <= d.size()) {
            std::size_t fl = 2 + itch::be16(d.data() + off);
            if (p.len + fl > kMaxPayload - kMoldHeader) break;
            p.len += fl; off += fl; ++p.count;
        }
        seq += p.count; msgs += p.count;
        pk.push_back(p);
    }

    // Receiver socket: bind, join the group on the loopback interface.
    int rs = socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1;
    setsockopt(rs, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(rs, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    int rcvbuf = 8 << 20;
    while (rcvbuf > 65536 && setsockopt(rs, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf) != 0) rcvbuf /= 2;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(rs, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) { std::perror("bind"); return 1; }
    ip_mreq mreq{};
    mreq.imr_multiaddr.s_addr = inet_addr(group);
    mreq.imr_interface.s_addr = inet_addr("127.0.0.1");
    if (setsockopt(rs, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) != 0) { std::perror("IP_ADD_MEMBERSHIP"); return 1; }

    // Sender socket: multicast out of the loopback interface, loop enabled.
    int ss = socket(AF_INET, SOCK_DGRAM, 0);
    in_addr lo{};
    lo.s_addr = inet_addr("127.0.0.1");
    setsockopt(ss, IPPROTO_IP, IP_MULTICAST_IF, &lo, sizeof lo);
    unsigned char loop = 1, ttl = 0;
    setsockopt(ss, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
    setsockopt(ss, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(static_cast<std::uint16_t>(port));
    dst.sin_addr.s_addr = inet_addr(group);

    std::vector<std::uint64_t> sent_at(pk.size(), 0);
    auto q = std::make_unique<SPSCQueue<BookEvent, 4096>>();
    auto mgr = std::make_unique<BookManager>();
    LatencyRecorder rec(msgs);
    std::atomic<bool> sender_done{false};
    std::uint64_t rx_packets = 0, rx_msgs = 0, gaps = 0, lost_msgs = 0, sent_ok = 0;

    std::thread books([&] {
        prefer_fast_core();
        for (;;) {
            BookEvent e;
            if (!q->try_pop(e)) continue;
            if (e.type == 0) break;
            mgr->apply(e);
            rec.add(tsc::now() - e.t_enqueue);
        }
    });

    std::thread receiver([&] {
        prefer_fast_core();
        std::uint8_t buf[2048];
        std::uint64_t expected = 1, stamp = 0, idle_after_done = 0;
        auto sink = [&](const BookEvent& e) {
            BookEvent c = e;
            c.t_enqueue = stamp;
            while (!q->try_push(c)) {}
        };
        EventBuilder<decltype(sink)> eb(sink);
        for (;;) {
            // Busy-poll (non-blocking): no sleep/wake-up per packet.
            ssize_t n = recv(rs, buf, sizeof buf, MSG_DONTWAIT);
            if (n < 0) {
                if (sender_done.load()) {
                    if (++idle_after_done > 2'000'000) break;  // drained
                }
                continue;
            }
            idle_after_done = 0;
            if (n < static_cast<ssize_t>(kMoldHeader)) continue;
            const std::uint64_t s = itch::be64(buf + 10);
            const std::uint16_t count = itch::be16(buf + 18);
            if (s != expected) { ++gaps; lost_msgs += s - expected; }
            expected = s + count;
            ++rx_packets;
            // Packet index from its first sequence number: binary search.
            auto it = std::lower_bound(pk.begin(), pk.end(), s,
                                       [](const Packet& p, std::uint64_t v) { return p.seq < v; });
            stamp = sent_at[static_cast<std::size_t>(it - pk.begin())];
            rx_msgs += itch::parse_stream(buf + kMoldHeader, static_cast<std::size_t>(n) - kMoldHeader, eb).messages;
        }
        BookEvent end{};
        while (!q->try_push(end)) {}
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto t0 = std::chrono::steady_clock::now();
    {
        prefer_fast_core();
        std::uint8_t out[kMaxPayload];
        std::memcpy(out, "SYNTH00001", 10);
        const double period = 1e9 / pps / tsc::ns_per_tick();
        const std::uint64_t start = tsc::now();
        for (std::size_t i = 0; i < pk.size(); ++i) {
            const auto due = start + static_cast<std::uint64_t>(static_cast<double>(i) * period);
            while (tsc::now() < due) {}
            itch::put64(out + 10, pk[i].seq);
            itch::put16(out + 18, pk[i].count);
            std::memcpy(out + kMoldHeader, d.data() + pk[i].off, pk[i].len);
            sent_at[i] = tsc::now();
            if (sendto(ss, out, kMoldHeader + pk[i].len, 0, reinterpret_cast<sockaddr*>(&dst), sizeof dst) > 0)
                ++sent_ok;
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    sender_done.store(true);
    receiver.join();
    books.join();
    close(rs);
    close(ss);

    const double secs = std::chrono::duration<double>(t1 - t0).count();
    std::printf("UDP group=%s:%d iface=127.0.0.1 rcvbuf=%d bytes\n", group, port, rcvbuf);
    std::printf("UDP sent packets=%zu (ok=%llu) messages=%llu in %.2f s = %.2f Mmsg/s, target %.0f pkt/s\n",
                pk.size(), static_cast<unsigned long long>(sent_ok), static_cast<unsigned long long>(msgs),
                secs, static_cast<double>(msgs) / secs / 1e6, pps);
    std::printf("UDP received packets=%llu messages=%llu gaps=%llu lost_messages=%llu book_errors=%llu\n",
                static_cast<unsigned long long>(rx_packets), static_cast<unsigned long long>(rx_msgs),
                static_cast<unsigned long long>(gaps), static_cast<unsigned long long>(lost_msgs),
                static_cast<unsigned long long>(mgr->errors()));
    std::printf("UDP books: %zu resting orders after replay\n", mgr->total_orders());
    rec.print_summary("wire_to_book");
    rec.print_histogram("wire_to_book");
    return 0;
}
