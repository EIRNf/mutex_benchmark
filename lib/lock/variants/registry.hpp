#ifndef LOCK_VARIANTS_REGISTRY_HPP
#define LOCK_VARIANTS_REGISTRY_HPP

#pragma once

// Every lock variant and its registered name (LOCK_ALIGNMENT_PLAN.md).
// bench_utils.cpp adds these to its lock table when built with -Dinc_variants;
// scripts/builder.py passes that flag when a selected name has a "+" or starts
// with "ref_". the analysis command that compares each with its base lock (planned as
// scripts/variants.py) is not written yet.

#include "hierarchical.hpp"
#include "mcs_family.hpp"
#include "reference_ports.hpp"
#include "software.hpp"
#include "tas_family.hpp"
#include "ticket_family.hpp"

// X(name, type). "+now" is our lock rebuilt from the variant's own template
// with nothing switched: it must tie with the registered lock, or the
// comparison measures the template.
#define LOCK_VARIANTS(X)                                                                   \
    /* R1: the references themselves */                                                    \
    X("ref_litl_spinlock",    reference::LitlSpinlock)                                     \
    X("ref_litl_backoff",     reference::LitlBackoff)                                      \
    X("ref_litl_ticket",      reference::LitlTicket)                                       \
    X("ref_litl_partitioned", reference::LitlPartitioned)                                  \
    X("ref_litl_mcs",         reference::LitlMcs)                                          \
    X("ref_litl_clh",         reference::LitlClh)                                          \
    X("ref_litl_hmcs",        reference::LitlHmcs)                                         \
    X("ref_litl_cptltkt",     reference::LitlCptltkt)                                      \
    X("ref_slock_spinlock",   reference::SlockSpinlock)                                    \
    X("ref_slock_ttas",       reference::SlockTtas)                                        \
    X("ref_slock_ticket",     reference::SlockTicket)                                      \
    X("ref_slock_alock",      reference::SlockAlock)                                       \
    X("ref_slock_mcs",        reference::SlockMcs)                                         \
    /* R2: the spin family from one template; first today's locks */                       \
    X("hard_spin+now",        HardSpinPreset)                                              \
    X("ttas+now",             TtasPreset)                                                  \
    X("exp_spin+now",         ExpSpinPreset)                                               \
    X("cxl_fast_exp+now",     CxlFastExpPreset)                                            \
    X("hard_spin+ownline",    BasicTasLock<TestAndSet, Exchange, NoBackOff, OwnLine>)      \
    X("ttas+ownline",         BasicTasLock<TestTestAndSet, Exchange, HintWhileBusy, OwnLine>) \
    X("ttas+weakcas",         BasicTasLock<TestTestAndSet, WeakCas, HintWhileBusy>)        \
    X("ttas+prefetchw",       BasicTasLock<TestTestAndSet, PrefetchedExchange, HintWhileBusy>) \
    X("ttas+random",          BasicTasLock<TestTestAndSet, Exchange, RandomWhenLost<1000>>) \
    X("ttas+restart",         BasicTasLock<TestTestAndSet, WeakCas, RestartingExponential>) \
    X("exp_spin+tas250ns",    TasBackOff<250>)                                             \
    X("exp_spin+tas1us",      TasBackOff<1000>)                                            \
    X("exp_spin+tas4us",      TasBackOff<4000>)                                            \
    X("exp_spin+tas16us",     TasBackOff<16000>)                                           \
    X("exp_spin+ttas250ns",   TtasBackOff<250>)                                            \
    X("exp_spin+ttas1us",     TtasBackOff<1000>)                                           \
    X("exp_spin+ttas4us",     TtasBackOff<4000>)                                           \
    X("exp_spin+ttas16us",    TtasBackOff<16000>)                                          \
    /* R3 */                                                                               \
    X("ticket+now",           TicketVariant<TicketNow>)                                    \
    X("ticket+store",         TicketVariant<TicketStore>)                                  \
    X("ticket+line",          TicketVariant<TicketLine>)                                   \
    X("ticket+split",         TicketVariant<TicketSplit>)                                  \
    X("ticket+32",            TicketVariant<Ticket32>)                                     \
    X("ticket+noyield",       TicketVariant<TicketNoYield>)                                \
    X("ticket+yield20us",     TicketVariant<TicketYieldAfter<20000>>)                      \
    X("ticket+yield100us",    TicketVariant<TicketYieldAfter<100000>>)                     \
    X("ticket+prop30ns",      TicketVariant<TicketProportional<30>>)                       \
    X("ticket+prop100ns",     TicketVariant<TicketProportional<100>>)                      \
    X("ticket+prop300ns",     TicketVariant<TicketProportional<300>>)                      \
    /* R4 */                                                                               \
    X("mcs+now",              McsVariant<McsNow>)                                          \
    X("mcs+relaxed",          McsVariant<McsRelaxed>)                                      \
    X("mcs+once",             McsVariant<McsOnce>)                                         \
    X("mcs+lean",             McsVariant<McsLean>)                                         \
    X("mcs+flagfirst",        McsVariant<McsFlagFirst>)                                    \
    X("mcs+twolines",         McsVariant<McsTwoLines>)                                     \
    X("mcs+hint",             McsVariant<McsHint>)                                         \
    X("mcs+yield20us",        McsVariant<McsYieldAfter<20000>>)                            \
    X("mcs+yield100us",       McsVariant<McsYieldAfter<100000>>)                           \
    X("mcs+prefetchw",        McsVariant<McsPrefetched>)                                   \
    X("mcs+localnodes",       McsVariant<McsLocalNodes>)                                   \
    /* R5 */                                                                               \
    X("hmcs+now",             HmcsVariant<HmcsNow>)                                        \
    X("hmcs+pad",             HmcsVariant<HmcsPad>)                                        \
    X("hmcs+region",          HmcsVariant<HmcsRegion>)                                     \
    X("hmcs+l3",              HmcsVariant<HmcsL3>)                                         \
    X("hmcs+l3x100",          HmcsVariant<HmcsL3x100>)                                     \
    X("cohortPTicket+now",    CohortVariant<CohortNow>)                                    \
    X("cohortPTicket+plain",  CohortVariant<CohortPlain>)                                  \
    X("cohortPTicket+100",    CohortVariant<Cohort100>)                                    \
    X("cohortPTicket+region", CohortVariant<CohortRegion>)                                 \
    X("cohortPTicket+l3",     CohortVariant<CohortL3>)                                     \
    X("cohortPTicket+l3plain", CohortVariant<CohortL3Plain>)                               \
    X("hclh+l3",              HclhL3)                                                      \
    X("hbo+l3",               HboL3)                                                       \
    /* R6 */                                                                               \
    X("yang+fences",          YangFences<true>)                                            \
    X("yang+onefence",        YangFences<false>)                                           \
    X("lamport+nofast",       LamportVariant<false>)                                       \
    X("lamport+split",        LamportVariant<true>)                                        \
    X("bakery+packed",        BakeryPacked)                                                \
    X("knuth+noturn",         KnuthNoTurn)                                                 \
    X("szymanski+2to4",       Szymanski2To4)                                               \
    X("linear_bl_elevator+struct", LinearBlElevatorStruct)

namespace variants {
// The type of each entry, resolved in this namespace.
template <FixedString kName>
struct Registered;
#define LOCK_VARIANT_TYPE(Name, ...) \
    template <> struct Registered<Name> { using Type = Named<Name, __VA_ARGS__>; };
LOCK_VARIANTS(LOCK_VARIANT_TYPE)
#undef LOCK_VARIANT_TYPE
}  // namespace variants

#endif  // LOCK_VARIANTS_REGISTRY_HPP
