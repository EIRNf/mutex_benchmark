#ifndef LINEARIZABLE_COUNTING_LOCK_HPP
#define LINEARIZABLE_COUNTING_LOCK_HPP

#pragma once

// =============================================================================
// Linearizable-Window Counting Locks — family umbrella header
//
// Lock designs that combine a counting network (bitonic_networks.hpp) with a
// mutual-exclusion protocol. One design per file; this header includes them
// all and defines the concrete benchmark aliases (Section 5) so existing
// includers keep working unchanged.
//
// Based on:
//   [1] Lynch, Shavit, Shvartsman (1996) — "Counting Networks Are Practically
//       Linearizable"  (PODC 96)
//   [2] Herlihy, Shavit, Waarts (1996) — "Linearizable Counting Networks"
//       (Distributed Computing)
//
// Theory: LINEARIZABLE_COUNTING_ANALYSIS.md.  Measured comparisons against
// the rest of the suite + redundancy register: COUNTING_LOCKS.md.
//
// ── Family index (honest taxonomy) ──────────────────────────────────────────
//
//  Design  File                                  Ordering comes from
//  ──────  ────────────────────────────────────  ─────────────────────────────
//  A       wire_indexed_counting_lock.hpp        NETWORK (wire, round) with
//          (lw_*)                                per-wire slot service;
//                                                residual instability
//                                                under short timeout
//                                                stress is documented
//                                                in-file
//  B       sequenced_counting_lock.hpp           bitonic: NETWORK output value
//          (seq_*)                               periodic: dense ticket fallback;
//                                                slot handoff + now_serving_
//  C       waiting_filter_counting_lock.hpp      bitonic: NETWORK output value
//          (wf_*)                                periodic: dense ticket fallback;
//                                                HSW §3 phase-bit waiting ring
//  F       bounded_overtaking_counting_lock.hpp  global fetch_add ticket;
//          (bo_*)                                K-bounded overtaking of
//                                                unregistered successors
//  G       heartbeat_counting_lock.hpp           global fetch_add ticket;
//          (hb_*)                                overtaking gated on waiter
//                                                heartbeats (liveness signal)
//  D       skew_filter_counting_lock.hpp         global fetch_add ticket;
//          (skew_*)                              HSW filter as OVERHEAD MODEL
//  E       (removed 2026-07-12)                  reverse-skew was behaviorally
//                                                identical to D — see D's file
//
// A is fully network-ordered. B/C are mixed: bitonic is network-ordered,
// periodic uses dense ticket fallback (periodic predecessor holes were
// observed under lock-shaped schedules). F/G keep global tickets ON PURPOSE —
// their overtaking/re-draw semantics require dense, immediately-known tokens.
// D keeps tickets because it is an overhead model with deliberately trivial
// ordering.
//
// The plain BitonicCountingLock/PeriodicCountingLock (bitonic_* /
// periodic_*, in bitonic_networks.hpp) are the family's predecessors:
// network-ordered like Design A, but with an O(n) waiting-thread scan at
// unlock; Design A replaced that scan with per-wire slot indexing.
// =============================================================================

#include "counting_lock_common.hpp"
#include "wire_indexed_counting_lock.hpp"
#include "sequenced_counting_lock.hpp"
#include "heartbeat_counting_lock.hpp"
#include "waiting_filter_counting_lock.hpp"

// =============================================================================
// SECTION 5: Concrete Type Aliases (benchmark names)
// =============================================================================

// ── Design A: Wire-Indexed (network-ordered; O(1)/O(W) unlock) ──────────────
// The bitonic aliases that were parked on Designs B and C, and the other
// balancer variants, were removed on 2026-12-02.
using LWPeriodicCASLock      = WireIndexedPeriodicLock<BnCASSync>;

// ── Design B: Sequenced (network-ordered + slot handoff; O(1) unlock) ───────
// CAS-sync variants only, as a historical selection; with network-derived
// ordering (2026-07-14) software-sync variants would be coherent again —
// adding them is an open option.
using SeqBitonicCASLock      = SeqBitonicLock<BnCASSync>;

// ── Design G: Heartbeat-overtaking — CAS only ───────────────────────────────
using HbBitonicCASLock  = HbBitonicLock<BnCASSync>;

// ── Design C: Waiting-Filter (network-ordered + phase-bit ring; O(1) unlock) ─
// One RMW balancer and one RMW-free one; the other variants were removed on
// 2026-12-02. Designs D (skew_*) and F (bo_*) were removed the same day.
using WFBitonicCASLock      = WFBitonicLock<BnCASSync>;
using WFBitonicBakeryLock   = WFBitonicLock<BnBakerySync>;


#endif // LINEARIZABLE_COUNTING_LOCK_HPP
