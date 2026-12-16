# SOT — Quant Internship

## Objective
Maximize probability of Tier-1 quant internship offer.

## Decision (LOCKED)
- ONE GitHub project only
- Project: C++ Order Book / Matching Engine
- Status: **COMPLETE**

## GitHub Repository
https://github.com/Yorian-melki/orderbook

## MVP Delivered
| Artifact | Status |
|----------|--------|
| src/order.hpp | ✓ |
| src/order_book.hpp | ✓ |
| src/matching_engine.hpp | ✓ |
| src/tests.cpp | ✓ 14/14 pass (O3 and ASan/UBSan) |
| src/benchmark.cpp | ✓ batched: add 82.5 / match 130.4 / cancel 204.0 ns (see results/bench5_M1.txt) |
| README.md | ✓ |

## Proof Delivered
| Proof | Target | Actual |
|-------|--------|--------|
| Correctness | tests | 14/14 pass, incl. 200,000 random ops vs reference model |
| Latency (median, batched) | ≤10 μs | add 82.5 ns, match 130.4 ns, cancel 204.0 ns |
| Latency (P99) | n/a | not measured (batched timing cannot give a per-op P99) |
| Understanding | README | Architecture + trade-offs |

## Environment
| Fact | Value |
|------|-------|
| OS | macOS arm64 |
| Compiler | Apple clang 15.0.0 |
| Hardware | Apple M1 |

## Next Phase
Use this project to apply to quant internships.

## Completed Actions
| Action | Outcome |
|--------|---------|
| Verify C++ compiler | ✓ clang 15.0.0 |
| Create order.hpp | ✓ compiles |
| Create order_book.hpp | ✓ compiles |
| Create matching_engine.hpp | ✓ compiles |
| Create tests.cpp | ✓ 5/5 pass (v1) |
| Create benchmark.cpp | ✓ v1 per-op timing (superseded) |
| Create README.md | ✓ complete |
| Push to GitHub | ✓ public |
| Fix duplicate-ID bug, O(1) cancel, batched benchmark (branch fix/correctness, 2026-12-01) | ✓ 14/14 tests |
| SPSC queue, ITCH 5.0 feed handler, latency histograms, UDP replay, CI (branch feature/itch-feed-spsc, 2026-12-16) | ✓ 26 tests (14+5+7), ASan/UBSan + TSan clean locally; numbers in results/latest_2026-12-16.txt |
