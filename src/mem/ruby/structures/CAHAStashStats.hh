/* Copyright (c) 2026 DynAMO/Delegato Paper Reproduction */
#ifndef __MEM_RUBY_STRUCTURES_CAHA_STASH_STATS_HH__
#define __MEM_RUBY_STRUCTURES_CAHA_STASH_STATS_HH__
#include "base/statistics.hh"
#include "base/types.hh"
#include <algorithm>
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>
#include "mem/ruby/structures/CacheMemory.hh"
#include "mem/ruby/structures/CAHAStashPolicy.hh"
#include "mem/ruby/structures/CAHAGatePolicy.hh"
#include "mem/ruby/system/RubySystem.hh"
#include "mem/ruby/common/MachineID.hh"
#include "mem/ruby/common/IntVec.hh"
#include "mem/ruby/slicc_interface/AbstractCacheEntry.hh"
namespace gem5 { namespace ruby {
// The comparison policies observe the other die without charging a
// synchronization delay. Count those observations independently of traffic.
struct CAHAGateState : statistics::Group
{
    const int mode;
    GatePolicy policy;
    statistics::Scalar remoteQueries, directLocal;
    statistics::Vector roles, dsrMisses, dsrPsel;
    statistics::AverageVector dsrSendFraction;
    statistics::Vector dsrFollowerCandidates, dsrFollowerOffers;
    statistics::Vector sslReads, sslMisses;

    CAHAGateState(RubySystem *system, int mode)
      : statistics::Group(system, "cahaGate"), mode(mode),
        ADD_STAT(remoteQueries, "Decisions using remote role or SSL metadata"),
        ADD_STAT(directLocal, "Home-local offers bypassing the predictor"),
        ADD_STAT(roles, "Source and target roles on evaluated candidates"),
        ADD_STAT(dsrMisses, "Demand DRAM reads per dedicated or follower group"),
        ADD_STAT(dsrPsel, "Current spill/receive selector on each die"),
        ADD_STAT(dsrSendFraction, "Fraction of time each die selects spill"),
        ADD_STAT(dsrFollowerCandidates, "Evaluated DSR followers by source die"),
        ADD_STAT(dsrFollowerOffers, "Eligible DSR follower offers by source die"),
        ADD_STAT(sslReads, "CA demand reads training SSL by die"),
        ADD_STAT(sslMisses, "CA demand misses training SSL by die")
    {
        for (auto *v : {&dsrPsel, &dsrFollowerCandidates, &dsrFollowerOffers,
                        &sslReads, &sslMisses})
            v->init(2);
        dsrSendFraction.init(2).precision(6);
        dsrMisses.init(5);
        const char *groups[] = {"send0", "receive0", "send1", "receive1",
                                "follower"};
        for (unsigned i = 0; i < 5; ++i)
            dsrMisses.subname(i, groups[i]);
        roles.init(9);
        const std::string names[] = {"receive", "neutral", "send"};
        for (unsigned src = 0; src < 3; ++src)
            for (unsigned dst = 0; dst < 3; ++dst)
                roles.subname(3 * src + dst, names[src] + "_" + names[dst]);
    }

    void preDumpStats() override {
        statistics::Group::preDumpStats();
        if (GatePolicy::isDsr(mode)) {
            for (unsigned die = 0; die < 2; ++die)
                dsrPsel[die] = policy.psel(die);
        }
    }

    void dramRead(Addr addr, unsigned slice) {
        const unsigned group = policy.dramMiss(addr, slice);
        ++dsrMisses[group];
        if (group != GatePolicy::Follower) {
            const unsigned die = group / 2;
            dsrSendFraction[die] = policy.psel(die) >= 512;
        }
    }

    bool select(Addr addr, unsigned slice, unsigned src, bool cross, int srcSsl) {
        const auto d = policy.decide(mode, addr, slice, src, cross, srcSsl);
        if (d.bypass) {
            ++directLocal;
            return d.offer;
        }
        ++remoteQueries;
        if (GatePolicy::isDsr(mode)) {
            ++roles[(d.sourceSends ? 6 : 0) + (d.targetReceives ? 0 : 2)];
            if (GatePolicy::group(addr, slice) == GatePolicy::Follower) {
                ++dsrFollowerCandidates[src];
                if (d.offer)
                    ++dsrFollowerOffers[src];
            }
        } else {
            const auto role = [](int level) {
                return level < 16 ? 0 : (level == 31 ? 2 : 1);
            };
            ++roles[3 * role(srcSsl) + role(d.targetSsl)];
        }
        return d.offer;
    }
};

class CAHAStashStats {
  public:
    struct EvictRecord { int evictorDie; bool isDirty; Tick evictTick; bool wasRemoteToHA; };
    struct CAProbeResult {
        bool valid = false;
        bool hazard = false;
        int invalidWays = 0;
        int cleanReplicaNoSharerWays = 0;
        int cleanUniqueNoSharerWays = 0;
    };

    template <typename TbeTableT, typename EntryT, typename StateT>
    CAHAStashStats(statistics::Group *parent, const CacheMemory *cache,
                   const TbeTableT *tbes,
                   const TbeTableT *snpTbes, const TbeTableT *replTbes,
                   bool isCA, int chipletId, int sliceId,
                   MachineID machine,
                   const IntVec &nodeIdToChiplet, MachineType cacheType,
                   const EntryT *, StateT cleanShared, StateT cleanUnique,
                   StateT dirtyShared, StateT dirtyUnique, bool elastic,
                   int sdmSets, int mode, RubySystem *system)
        : nodeIdToChiplet(nodeIdToChiplet), cacheType(cacheType),
          chiplet(chipletId), slice(sliceId), caElastic(elastic),
          stats(parent, *this)
    {
        if (GatePolicy::isGate(mode)) {
            if (!system->cahaGate)
                system->cahaGate = std::make_shared<CAHAGateState>(system, mode);
            gate = system->cahaGate.get();
            assert(gate->mode == mode && sdmSets == 0);
        }
        if (sdmSets && isCA)
            caSdm.emplace(&stats, sdmSets);
        else if (sdmSets)
            haSdm.emplace(&stats);
        if (isCA && chipletId >= 0 && sliceId >= 0) {
            registeredProbeKey = makeKey(chipletId, sliceId);
            machineRegistry()[*registeredProbeKey] = machine;
            scanCaSet = [cache, tbes, snpTbes, replTbes, cleanShared,
                         cleanUnique, dirtyShared, dirtyUnique](
                            Addr line, Tick now, Tick coldTicks,
                            bool chooseVictim) {
                CaSet set;
                std::vector<const AbstractCacheEntry *> entries;
                cache->getSetEntriesReadOnly(line, entries, set.invalidWays);
                if (set.invalidWays > 0 || !chooseVictim) {
                    return set;
                }

                std::array<const EntryT *, 3> oldest{};
                for (const auto *entry : entries) {
                    const auto *ce = static_cast<const EntryT *>(entry);
                    set.stashedWays += ce->m_is_stashed;
                    const bool clean = ce->m_state == cleanShared ||
                                       ce->m_state == cleanUnique;
                    const bool dirty = ce->m_state == dirtyShared ||
                                       ce->m_state == dirtyUnique;
                    const Tick lastTouch = ce->getLastAccess();
                    const Addr addr = ce->m_Address;
                    if ((!clean && !dirty) || tbes->isPresent(addr) ||
                        snpTbes->isPresent(addr) || replTbes->isPresent(addr)) {
                        continue;
                    }
                    if (!ce->m_is_stashed &&
                        (now < lastTouch || now - lastTouch < coldTicks)) {
                        continue;
                    }

                    const auto kind = ce->m_is_stashed ? 2 : (clean ? 0 : 1);
                    if (!oldest[kind] ||
                        lastTouch < oldest[kind]->getLastAccess()) {
                        oldest[kind] = ce;
                        set.victims[kind] = addr;
                    }
                }
                return set;
            };
            probeRegistry()[*registeredProbeKey] =
                [cache, tbes, snpTbes, replTbes, cleanShared, cleanUnique](Addr line) {
                    CAProbeResult res;
                    if (!cache) return res;
                    res.valid = true;
                    res.hazard = tbes->isPresent(line) ||
                                 snpTbes->isPresent(line) ||
                                 replTbes->isPresent(line);
                    std::vector<const AbstractCacheEntry *> entries;
                    cache->getSetEntriesReadOnly(line, entries, res.invalidWays);
                    for (const auto *entry : entries) {
                        const auto *ce = static_cast<const EntryT *>(entry);
                        // SC and UC exclude the RSC/RU states that represent
                        // upstream requesters, so these entries have no sharer.
                        if (ce->m_state == cleanShared)
                            ++res.cleanReplicaNoSharerWays;
                        if (ce->m_state == cleanUnique)
                            ++res.cleanUniqueNoSharerWays;
                    }
                    return res;
                };
        }
    }
    ~CAHAStashStats() {
        if (registeredProbeKey) {
            probeRegistry().erase(*registeredProbeKey);
            machineRegistry().erase(*registeredProbeKey);
        }
    }

    void recordHaCopyBack(Addr lineAddr, int srcDie, int haDie, int sliceId,
                          Tick tick, bool isDirty, bool otherSharer) {
        const bool remote = srcDie != haDie;
        if (remote) {
            if (isDirty) ++stats.haEvictRemoteWBFull;
            else ++stats.haEvictRemoteWEFull;
        } else {
            if (isDirty) ++stats.haEvictLocalWBFull;
            else ++stats.haEvictLocalWEFull;
        }
        recordHaEviction(lineAddr, srcDie, haDie, sliceId, tick, isDirty, otherSharer);
    }

    void recordHaEviction(Addr lineAddr, int srcDie, int haDie, int sliceId,
                          Tick tick, bool isDirty, bool otherSharer) {
        const bool remote = srcDie != haDie;
        if (otherSharer) {
            ++stats.haEvictPeerAlreadyCached;
        } else {
            ++stats.haEvictNoOtherSharer;
            recordHaEvictShadow(lineAddr, srcDie, isDirty, tick, remote);
            if (remote) probeCoLocatedCA(haDie, sliceId, lineAddr);
        }
    }

    void recordHaEvictShadow(Addr lineAddr, int evictorDie, bool isDirty,
                             Tick curTick, bool wasRemoteToHA) {
        evictShadow[lineAddr] = {evictorDie, isDirty, curTick, wasRemoteToHA};
    }
    void eraseHaEvictShadow(Addr lineAddr) { evictShadow.erase(lineAddr); }
    void clearShadowState() {
        evictShadow.clear();
        haCrossDieExp = 0;
        haCrossDieSkip = 0;
        caStashWays = 14;
        clearCaEpoch();
    }

    void incHaWriteEvictOrEvict() { ++stats.haWriteEvictOrEvict; }
    void incHaWriteEvictOrEvictData() { ++stats.haWriteEvictOrEvictData; }
    void incHaWriteEvictOrEvictDrop() { ++stats.haWriteEvictOrEvictDrop; }

    bool selectDynamicStash(bool crossDie) {
        const bool wasEnabled = policy.enabled;
        const bool offer = policy.select(crossDie);
        if (crossDie) {
            ++stats.haDynamicCandidates;
            if (offer) {
                ++stats.haDynamicOffers;
                ++(wasEnabled ? stats.haDynamicSystemOffers : stats.haDynamicProbes);
            } else {
                ++stats.haDynamicSuppressed;
            }
        } else {
            ++stats.haDynamicRemoteSourceCandidates;
        }
        if (policy.atBoundary()) {
            ++stats.haDynamicWindows;
            if (policy.pressurePass) ++stats.haDynamicPressurePass;
            if (policy.latencyPass) ++stats.haDynamicLatencyPass;
            if (policy.pressurePass && policy.latencyPass) ++stats.haDynamicSystemVotes;
            ++(policy.enabled ? stats.haDynamicSystemWindows :
                                stats.haDynamicLocalWindows);
        }
        if (policy.enabled != wasEnabled) {
            ++(policy.enabled ? stats.haDynamicEnables : stats.haDynamicDisables);
        }
        return offer;
    }

    void gateDramRead(Addr addr) { gate->dramRead(addr, slice); }
    void gateRead(Addr addr, bool miss) {
        gate->policy.access(addr, slice, chiplet, miss);
        ++gate->sslReads[chiplet];
        if (miss)
            ++gate->sslMisses[chiplet];
    }
    int gateSsl(Addr addr) const {
        return gate->policy.ssl(addr, slice, chiplet);
    }
    bool selectGateStash(Addr addr, int src, bool cross, int srcSsl) {
        return gate->select(addr, slice, src, cross, srcSsl);
    }

    void recordGateCandidate(bool cross) { ++stats.haStashCandidates[cross]; }

    // A local use can precede a successful demand DCT. Only a DCT or
    // removal discharges a pending placement, including across stat resets.
    void recordStashFill(Addr addr) {
        const auto path = stashPath(addr);
        ++stats.caStashFills[path];
        ++pending[path];
    }
    void recordStashDct(Addr addr) {
        const auto path = stashPath(addr);
        ++stats.caStashFirstDct[path];
        assert(pending[path]);
        --pending[path];
    }
    void recordStashUnused(Addr addr) {
        const auto path = stashPath(addr);
        ++stats.caStashUnused[path];
        assert(pending[path]);
        --pending[path];
    }
    void recordStashLocal(Addr addr) { ++stats.caStashLocalUses[stashPath(addr)]; }

    bool selectSdmStash(Addr addr, int mode, int slice, int sets) {
        const auto group = Sdm::group(Sdm::rank(addr, slice), sets);
        const bool wasEnabled = policy.enabled;
        const bool offer = policy.selectSdm(mode, group);
        if (group == Sdm::Follower) {
            ++haSdm->haSdmFollowerCandidates;
            if (offer)
                ++haSdm->haSdmFollowerOffers;
        } else {
            ++(offer ? haSdm->haSdmLeaderOffers : haSdm->haSdmLeaderSuppressed);
        }
        if (policy.atBoundary()) {
            ++haSdm->haSdmWindows;
            ++haSdm->haSdmBusyAtVote[policy.previousSdmBusy];
            if (policy.votedSystem())
                ++haSdm->haSdmVotes;
            if (mode > Sdm::BA && policy.enabled != wasEnabled)
                ++(policy.enabled ? haSdm->haSdmEnables : haSdm->haSdmDisables);
        }
        return offer;
    }

    void observeSdmAdmission(int busy) {
        policy.feedback(busy);
        ++haSdm->haSdmResponseBusy[busy];
    }

    int sdmBusy() const { return caSdm->monitor.busy; }

    void sdmRead(Addr addr, int mode, int slice, int sets, int window, bool miss) {
        const auto rank = Sdm::rank(addr, slice);
        const auto group = Sdm::group(rank, sets);
        if (group == Sdm::Follower)
            return;
        auto &s = *caSdm;
        ++s.sdmSetAccesses[rank];
        ++(group == Sdm::Group0 ? s.sdmGroup0Accesses : s.sdmGroup1Accesses);
        if (miss) {
            ++s.sdmSetMisses[rank];
            ++(group == Sdm::Group0 ? s.sdmGroup0Misses : s.sdmGroup1Misses);
        }
        s.monitor.read(Sdm::systemLeader(mode, group), miss);
        s.publish(window);
    }

    void sdmFill(Addr addr, int mode, int slice, int sets, int window) {
        const auto rank = Sdm::rank(addr, slice);
        if (Sdm::systemLeader(mode, Sdm::group(rank, sets))) {
            ++caSdm->sdmSystemStashFills;
            ++caSdm->sdmSetFills[rank];
            ++caSdm->monitor.fills;
            caSdm->publish(window);
        }
    }

    void sdmDct(Addr addr, int mode, int slice, int sets) {
        const auto rank = Sdm::rank(addr, slice);
        if (Sdm::systemLeader(mode, Sdm::group(rank, sets))) {
            ++caSdm->sdmSystemStashDct;
            ++caSdm->sdmSetDct[rank];
            ++caSdm->monitor.useful;
        }
    }

    void sdmUnused(Addr addr, int mode, int slice, int sets) {
        const auto rank = Sdm::rank(addr, slice);
        if (Sdm::systemLeader(mode, Sdm::group(rank, sets))) {
            ++caSdm->sdmSystemStashUnused;
            ++caSdm->sdmSetUnused[rank];
        }
    }

    void observeDemand(bool dct, Tick ticks) {
        policy.demand(dct, ticks);
        ++(dct ? stats.haDynamicDctSamples : stats.haDynamicDdrSamples);
        (dct ? stats.haDynamicDctTicks : stats.haDynamicDdrTicks) += ticks;
    }

    void observeAdmission(bool pull, Tick ticks) {
        ++stats.haDynamicResponses;
        stats.haDynamicResponseTicks += ticks;
        if (pull) ++stats.haDynamicAcceptedResponses;
        else ++stats.haDynamicRejectedResponses;
    }

    void incCaStashReused() { ++stats.caStashReused; }

    void incHaStashEligible() { ++stats.haStashEligible; }
    void incHaStashSkippedNoStash() { ++stats.haStashSkippedNoStash; }

    bool haCheckCooldownAndCount(bool isCrossDie) {
        if (isCrossDie && haCrossDieSkip > 0) {
            --haCrossDieSkip;
            ++stats.haStashSkippedCooldown;
            return false;
        }
        return true;
    }

    void recordHaStashSent(bool isCrossDie, bool isDirty) {
        ++stats.haStashSentTotal;
        ++(isCrossDie ? stats.haStashSentCrossDie : stats.haStashSentLocal);
        ++(isDirty ? stats.haStashSentFromWB : stats.haStashSentFromWE);
    }

    void recordHaStashApproved(bool isCrossDie, bool isDirty) {
        ++stats.haStashApprovedTotal;
        ++(isCrossDie ? stats.haStashApprovedCrossDie :
                       stats.haStashApprovedLocal);
        ++(isDirty ? stats.haStashApprovedFromWB : stats.haStashApprovedFromWE);
        if (isCrossDie) {
            ++(isDirty ? stats.haStashApprovedCrossDieDirty :
                         stats.haStashApprovedCrossDieClean);
        } else {
            ++(isDirty ? stats.haStashApprovedLocalDirty :
                         stats.haStashApprovedLocalClean);
        }
        if (isDirty) {
            ++stats.haStashSavedDramWrites;
        }
        ++stats.haStashDataLines;
        if (isCrossDie) ++stats.haStashDataLinesCrossDie;
        if (isCrossDie) {
            haCrossDieExp = 0;
            haCrossDieSkip = 0;
        }
    }

    void recordHaStashRejected(bool isCrossDie, bool isDirty) {
        ++stats.haStashRejectedTotal;
        ++(isCrossDie ? stats.haStashRejectedCrossDie : stats.haStashRejectedLocal);
        ++(isDirty ? stats.haStashRejectedFromWB : stats.haStashRejectedFromWE);
        if (isCrossDie) {
            haCrossDieExp = std::min(6, haCrossDieExp + 1);
            haCrossDieSkip = 1 << haCrossDieExp;
        }
    }

    void recordHaStashFallback(bool isDirty) {
        ++(isDirty ? stats.haStashFallbackDramWrite :
                    stats.haStashFallbackCleanDrop);
    }

    void recordCaLocalAccess(bool /*isMiss*/) {
        if (caElastic) {
            maybeUpdateElasticQuota();
        }
    }

    void recordCaLocalCapEvict() {
        if (caElastic) {
            ++epLocalCapEvicts;
            maybeUpdateElasticQuota();
        }
    }

    void recordCaStashDctHit() {
        ++stats.caStashDctHits;
        ++epStashDctHits;
        maybeUpdateElasticQuota();
    }

    void recordCaStashLocalHit() { ++stats.caStashLocalHits; }

    void recordCaStashEvicted(bool wasHit) {
        if (wasHit) {
            ++stats.caStashEvictedUsed;
        } else {
            ++stats.caStashEvictedUnused;
            ++epStashEvictedUnused;
        }
        maybeUpdateElasticQuota();
    }

    int evaluateCaStashAdmission(Addr lineAddr, int caPolicy, Tick now,
                                Tick coldTicks, bool hasEntryOrTbe,
                                int freeSnpTbes, int freeReplTbes,
                                Addr &outVictimAddr, bool &outHasVictim) {
        ++stats.caStashRecvTotal;
        maybeUpdateElasticQuota();
        outVictimAddr = 0;
        outHasVictim = false;

        const auto reject = [this](statistics::Scalar &reason) {
            ++stats.caStashRejectedTotal;
            ++reason;
            return 0;
        };
        const auto approve = [this](int result, statistics::Scalar &reason) {
            ++stats.caStashApprovedTotal;
            ++reason;
            return result;
        };

        if (hasEntryOrTbe) {
            return reject(stats.caStashRejectedPresentOrTBE);
        }
        if (freeSnpTbes <= 2) {
            return reject(stats.caStashRejectedSnpTBEReserve);
        }
        // Telum changes insertion only. Use the same resource checks
        // and unfiltered victim selection as naive admission.
        if (caPolicy == 4)
            caPolicy = 0;
        const auto set = scanCaSet(lineAddr, now, coldTicks,
                                   caPolicy >= 2 && freeReplTbes > 2);
        if (set.invalidWays > 0) {
            return approve(1, stats.caStashApprovedInvalid);
        }
        if (freeReplTbes <= 2) {
            return reject(stats.caStashRejectedSnpTBEReserve);
        }
        if (caPolicy == 1) {
            return reject(stats.caStashRejectedNoColdOrQuota);
        }
        if (caPolicy == 0) {
            return approve(5, stats.caStashApprovedNaiveRepl);
        }

        const bool allowLocalVictim = caPolicy == 2 ||
                                      set.stashedWays < caStashWays;
        auto pick = [&](int kind, statistics::Scalar &reason) {
            outVictimAddr = *set.victims[kind];
            outHasVictim = true;
            return approve(2 + kind, reason);
        };
        if (allowLocalVictim && set.victims[0]) {
            return pick(0, stats.caStashApprovedColdClean);
        }
        if (allowLocalVictim && set.victims[1]) {
            return pick(1, stats.caStashApprovedColdDirty);
        }
        if ((caPolicy == 2 || caStashWays > 0) && set.victims[2]) {
            return pick(2, stats.caStashApprovedL4SelfRepl);
        }
        return reject(stats.caStashRejectedNoColdOrQuota);
    }

    MachineID lookupCaMachineId(int chipletId, int sliceId) const {
        auto it = machineRegistry().find(makeKey(chipletId, sliceId));
        return it == machineRegistry().end() ? MachineID() : it->second;
    }
    void recordHaDramRead(Addr lineAddr, int reqDie, int haDie,
                          Tick curTick, Tick clockPeriod) {
        ++stats.haDramReadTotal;
        if (reqDie == haDie) ++stats.haDramReadLocalReq;
        else ++stats.haDramReadRemoteReq;
        auto it = evictShadow.find(lineAddr);
        if (it == evictShadow.end()) return;
        const EvictRecord rec = it->second;
        evictShadow.erase(it);
        ++stats.haPreventableDramMissTotal;
        if (rec.wasRemoteToHA) {
            if (rec.isDirty) ++stats.haPreventableFromRemoteWB;
            else ++stats.haPreventableFromRemoteWE;
        } else {
            if (rec.isDirty) ++stats.haPreventableFromLocalWB;
            else ++stats.haPreventableFromLocalWE;
        }
        if (rec.wasRemoteToHA) {
            if (reqDie == haDie) ++stats.haRemoteEvictReusedByHomeDie;
            else ++stats.haRemoteEvictReusedByEvictorDie;
        }
        recordReuseCycles(curTick > rec.evictTick && clockPeriod > 0 ?
                          (curTick - rec.evictTick) / clockPeriod : 0);
    }
    void recordHaDctHit(int reqDie, int haDie) {
        ++stats.haDctHitTotal;
        if (reqDie == haDie) ++stats.haDctHitLocalReq;
        else ++stats.haDctHitRemoteReq;
    }
    void recordHaDramWrite(bool fromRemoteWB) {
        ++stats.haDramWriteTotal;
        if (fromRemoteWB) ++stats.haDramWriteFromRemoteWB;
        else ++stats.haDramWriteFromLocalWB;
    }
    // SLICC passes the already line-aligned transaction address.
    void probeCoLocatedCA(int chipletId, int sliceId, Addr lineAddr) {
        auto it = probeRegistry().find(makeKey(chipletId, sliceId));
        if (it == probeRegistry().end()) return;
        const CAProbeResult res = it->second(lineAddr);
        if (!res.valid) return;
        ++stats.haStashProbeTotal;
        stats.haStashProbeSumInvalidWays += res.invalidWays;
        stats.haStashProbeSumCleanReplicaNoSharerWays += res.cleanReplicaNoSharerWays;
        if (res.hazard) ++stats.haStashProbeHazardActiveTBE;
        else if (res.invalidWays > 0) ++stats.haStashProbeHasInvalidWay;
        else if (res.cleanReplicaNoSharerWays > 0) ++stats.haStashProbeHasCleanReplicaNoSharer;
        else if (res.cleanUniqueNoSharerWays > 0) ++stats.haStashProbeHasCleanUniqueNoSharer;
        else ++stats.haStashProbeNoSafeSlot;
    }
    int chipletForMachine(MachineID machine) const {
        const auto version = machine.getNum();
        return machine.getType() == cacheType &&
               version < nodeIdToChiplet.size() ? nodeIdToChiplet[version] : -1;
    }
    void recordCaHomeMiss(int caDie, Addr lineAddr) {
        if (((lineAddr >> 10) & 1) == caDie) ++stats.caMissLocalHome;
        else ++stats.caMissRemoteHome;
    }
    void recordCaDownstreamEviction(Addr lineAddr, int caDie,
                                    bool dirty, bool cleanEvict) {
        const bool localHome = (((lineAddr >> 10) & 1) == caDie);
        if (cleanEvict) {
            if (localHome) ++stats.caEvictLocalCleanShared;
            else ++stats.caEvictRemoteCleanShared;
        } else if (dirty) {
            if (localHome) ++stats.caEvictLocalWBFull;
            else ++stats.caEvictRemoteWBFull;
        } else {
            if (localHome) ++stats.caWriteEvictOrEvictLocal;
            else ++stats.caWriteEvictOrEvictRemote;
        }
    }
    void incCaReadHits() { ++stats.caReadHits; }
    void addCaReadHits(uint64_t n) { stats.caReadHits += n; }
    void incCaReadMisses() { ++stats.caReadMisses; }
    void addCaReadMisses(uint64_t n) { stats.caReadMisses += n; }
    void incCaWriteHits() { ++stats.caWriteHits; }
    void addCaWriteHits(uint64_t n) { stats.caWriteHits += n; }
    void incCaWriteMisses() { ++stats.caWriteMisses; }
    void addCaWriteMisses(uint64_t n) { stats.caWriteMisses += n; }
    void incCaMissLocalHome() { ++stats.caMissLocalHome; }
    void addCaMissLocalHome(uint64_t n) { stats.caMissLocalHome += n; }
    void incCaMissRemoteHome() { ++stats.caMissRemoteHome; }
    void addCaMissRemoteHome(uint64_t n) { stats.caMissRemoteHome += n; }
    void incCaAllocUnique() { ++stats.caAllocUnique; }
    void addCaAllocUnique(uint64_t n) { stats.caAllocUnique += n; }
    void incCaAllocShared() { ++stats.caAllocShared; }
    void addCaAllocShared(uint64_t n) { stats.caAllocShared += n; }
    void incCaEvictLocalWBFull() { ++stats.caEvictLocalWBFull; }
    void addCaEvictLocalWBFull(uint64_t n) { stats.caEvictLocalWBFull += n; }
    void incCaEvictRemoteWBFull() { ++stats.caEvictRemoteWBFull; }
    void addCaEvictRemoteWBFull(uint64_t n) { stats.caEvictRemoteWBFull += n; }
    void incCaEvictLocalWEFull() { ++stats.caEvictLocalWEFull; }
    void addCaEvictLocalWEFull(uint64_t n) { stats.caEvictLocalWEFull += n; }
    void incCaEvictRemoteWEFull() { ++stats.caEvictRemoteWEFull; }
    void addCaEvictRemoteWEFull(uint64_t n) { stats.caEvictRemoteWEFull += n; }
    void incCaEvictLocalCleanShared() { ++stats.caEvictLocalCleanShared; }
    void addCaEvictLocalCleanShared(uint64_t n) { stats.caEvictLocalCleanShared += n; }
    void incCaEvictRemoteCleanShared() { ++stats.caEvictRemoteCleanShared; }
    void addCaEvictRemoteCleanShared(uint64_t n) { stats.caEvictRemoteCleanShared += n; }
    void incHaEvictRemoteWBFull() { ++stats.haEvictRemoteWBFull; }
    void addHaEvictRemoteWBFull(uint64_t n) { stats.haEvictRemoteWBFull += n; }
    void incHaEvictRemoteWEFull() { ++stats.haEvictRemoteWEFull; }
    void addHaEvictRemoteWEFull(uint64_t n) { stats.haEvictRemoteWEFull += n; }
    void incHaEvictRemoteEvict() { ++stats.haEvictRemoteEvict; }
    void addHaEvictRemoteEvict(uint64_t n) { stats.haEvictRemoteEvict += n; }
    void incHaEvictLocalWBFull() { ++stats.haEvictLocalWBFull; }
    void addHaEvictLocalWBFull(uint64_t n) { stats.haEvictLocalWBFull += n; }
    void incHaEvictLocalWEFull() { ++stats.haEvictLocalWEFull; }
    void addHaEvictLocalWEFull(uint64_t n) { stats.haEvictLocalWEFull += n; }
    void incHaEvictLocalEvict() { ++stats.haEvictLocalEvict; }
    void addHaEvictLocalEvict(uint64_t n) { stats.haEvictLocalEvict += n; }
    void incHaEvictPeerAlreadyCached() { ++stats.haEvictPeerAlreadyCached; }
    void addHaEvictPeerAlreadyCached(uint64_t n) { stats.haEvictPeerAlreadyCached += n; }
    void incHaEvictNoOtherSharer() { ++stats.haEvictNoOtherSharer; }
    void addHaEvictNoOtherSharer(uint64_t n) { stats.haEvictNoOtherSharer += n; }
    void incHaDramReadTotal() { ++stats.haDramReadTotal; }
    void addHaDramReadTotal(uint64_t n) { stats.haDramReadTotal += n; }
    void incHaDramReadLocalReq() { ++stats.haDramReadLocalReq; }
    void addHaDramReadLocalReq(uint64_t n) { stats.haDramReadLocalReq += n; }
    void incHaDramReadRemoteReq() { ++stats.haDramReadRemoteReq; }
    void addHaDramReadRemoteReq(uint64_t n) { stats.haDramReadRemoteReq += n; }
    void incHaDctHitTotal() { ++stats.haDctHitTotal; }
    void addHaDctHitTotal(uint64_t n) { stats.haDctHitTotal += n; }
    void incHaDctHitLocalReq() { ++stats.haDctHitLocalReq; }
    void addHaDctHitLocalReq(uint64_t n) { stats.haDctHitLocalReq += n; }
    void incHaDctHitRemoteReq() { ++stats.haDctHitRemoteReq; }
    void addHaDctHitRemoteReq(uint64_t n) { stats.haDctHitRemoteReq += n; }
    void incHaDramWriteTotal() { ++stats.haDramWriteTotal; }
    void addHaDramWriteTotal(uint64_t n) { stats.haDramWriteTotal += n; }
    void incHaDramWriteFromRemoteWB() { ++stats.haDramWriteFromRemoteWB; }
    void addHaDramWriteFromRemoteWB(uint64_t n) { stats.haDramWriteFromRemoteWB += n; }
    void incHaDramWriteFromLocalWB() { ++stats.haDramWriteFromLocalWB; }
    void addHaDramWriteFromLocalWB(uint64_t n) { stats.haDramWriteFromLocalWB += n; }
    void incHaPreventableDramMissTotal() { ++stats.haPreventableDramMissTotal; }
    void addHaPreventableDramMissTotal(uint64_t n) { stats.haPreventableDramMissTotal += n; }
    void incHaPreventableFromRemoteWB() { ++stats.haPreventableFromRemoteWB; }
    void addHaPreventableFromRemoteWB(uint64_t n) { stats.haPreventableFromRemoteWB += n; }
    void incHaPreventableFromRemoteWE() { ++stats.haPreventableFromRemoteWE; }
    void addHaPreventableFromRemoteWE(uint64_t n) { stats.haPreventableFromRemoteWE += n; }
    void incHaPreventableFromLocalWB() { ++stats.haPreventableFromLocalWB; }
    void addHaPreventableFromLocalWB(uint64_t n) { stats.haPreventableFromLocalWB += n; }
    void incHaPreventableFromLocalWE() { ++stats.haPreventableFromLocalWE; }
    void addHaPreventableFromLocalWE(uint64_t n) { stats.haPreventableFromLocalWE += n; }
    void incHaRemoteEvictReusedByHomeDie() { ++stats.haRemoteEvictReusedByHomeDie; }
    void addHaRemoteEvictReusedByHomeDie(uint64_t n) { stats.haRemoteEvictReusedByHomeDie += n; }
    void incHaRemoteEvictReusedByEvictorDie() { ++stats.haRemoteEvictReusedByEvictorDie; }
    void addHaRemoteEvictReusedByEvictorDie(uint64_t n) { stats.haRemoteEvictReusedByEvictorDie += n; }
    void incHaStashProbeTotal() { ++stats.haStashProbeTotal; }
    void addHaStashProbeTotal(uint64_t n) { stats.haStashProbeTotal += n; }
    void incHaStashProbeHazardActiveTBE() { ++stats.haStashProbeHazardActiveTBE; }
    void addHaStashProbeHazardActiveTBE(uint64_t n) { stats.haStashProbeHazardActiveTBE += n; }
    void incHaStashProbeHasInvalidWay() { ++stats.haStashProbeHasInvalidWay; }
    void addHaStashProbeHasInvalidWay(uint64_t n) { stats.haStashProbeHasInvalidWay += n; }
    void incHaStashProbeHasCleanReplicaNoSharer() { ++stats.haStashProbeHasCleanReplicaNoSharer; }
    void addHaStashProbeHasCleanReplicaNoSharer(uint64_t n) { stats.haStashProbeHasCleanReplicaNoSharer += n; }
    void incHaStashProbeHasCleanUniqueNoSharer() { ++stats.haStashProbeHasCleanUniqueNoSharer; }
    void addHaStashProbeHasCleanUniqueNoSharer(uint64_t n) { stats.haStashProbeHasCleanUniqueNoSharer += n; }
    void incHaStashProbeNoSafeSlot() { ++stats.haStashProbeNoSafeSlot; }
    void addHaStashProbeNoSafeSlot(uint64_t n) { stats.haStashProbeNoSafeSlot += n; }
    void incHaStashProbeSumInvalidWays() { ++stats.haStashProbeSumInvalidWays; }
    void addHaStashProbeSumInvalidWays(uint64_t n) { stats.haStashProbeSumInvalidWays += n; }
    void incHaStashProbeSumCleanReplicaNoSharerWays() { ++stats.haStashProbeSumCleanReplicaNoSharerWays; }
    void addHaStashProbeSumCleanReplicaNoSharerWays(uint64_t n) { stats.haStashProbeSumCleanReplicaNoSharerWays += n; }
    void recordReuseCycles(Tick cycles) {
        ++stats.haReuseCycleBuckets[cycles < 10000 ? 0 : cycles < 50000 ? 1 : cycles < 200000 ? 2 : cycles < 1000000 ? 3 : 4];
    }
  private:
    static int makeKey(int chipletId, int sliceId) { return (chipletId << 8) | (sliceId & 0xff); }
    static std::unordered_map<int, std::function<CAProbeResult(Addr)>> &probeRegistry() {
        static std::unordered_map<int, std::function<CAProbeResult(Addr)>> registry;
        return registry;
    }
    static std::unordered_map<int, MachineID> &machineRegistry() {
        static std::unordered_map<int, MachineID> registry;
        return registry;
    }
    std::unordered_map<Addr, EvictRecord> evictShadow;
    std::optional<int> registeredProbeKey;
    const IntVec &nodeIdToChiplet;
    const MachineType cacheType;
    const int chiplet, slice;
    CAHAGateState *gate = nullptr;
    std::array<unsigned, 2> pending{};
    unsigned stashPath(Addr addr) const {
        return int((addr >> 10) & 1) != chiplet;
    }

    struct CaSet {
        int invalidWays = 0;
        int stashedWays = 0;
        // Cold clean, cold dirty, and already stashed.
        std::array<std::optional<Addr>, 3> victims;
    };
    std::function<CaSet(Addr, Tick, Tick, bool)> scanCaSet;
    StashPolicy policy;
    int haCrossDieExp = 0;
    int haCrossDieSkip = 0;
    const bool caElastic;
    int caStashWays = 14;
    int epEvents = 0;
    int epLocalCapEvicts = 0;
    int epStashDctHits = 0;
    int epStashEvictedUnused = 0;

    void clearCaEpoch() {
        epEvents = epLocalCapEvicts = 0;
        epStashDctHits = epStashEvictedUnused = 0;
    }

    void maybeUpdateElasticQuota() {
        if (!caElastic || ++epEvents < 1024) {
            return;
        }
        ++stats.caStashQuotaUpdates;
        stats.caStashQuotaSum += caStashWays;
        if (epLocalCapEvicts >= 16 ||
            (epStashEvictedUnused >= 16 &&
             epStashEvictedUnused > epStashDctHits * 4)) {
            caStashWays = std::max(0, caStashWays - 4);
        } else if (epLocalCapEvicts < 4 ||
                   epStashDctHits > epStashEvictedUnused) {
            caStashWays = std::min(14, caStashWays + 2);
        }
        clearCaEpoch();
    }

    struct CAHAStatsGroup : public statistics::Group {
      CAHAStatsGroup(statistics::Group *parent, CAHAStashStats &owner)
        : statistics::Group(parent, "cahaStats"), owner(owner),
        ADD_STAT(caReadHits, "caReadHits count"),
        ADD_STAT(caReadMisses, "caReadMisses count"),
        ADD_STAT(caWriteHits, "caWriteHits count"),
        ADD_STAT(caWriteMisses, "caWriteMisses count"),
        ADD_STAT(caMissLocalHome, "caMissLocalHome count"),
        ADD_STAT(caMissRemoteHome, "caMissRemoteHome count"),
        ADD_STAT(caAllocUnique, "caAllocUnique count"),
        ADD_STAT(caAllocShared, "caAllocShared count"),
        ADD_STAT(caEvictLocalWBFull, "caEvictLocalWBFull count"),
        ADD_STAT(caEvictRemoteWBFull, "caEvictRemoteWBFull count"),
        ADD_STAT(caEvictLocalWEFull, "caEvictLocalWEFull count"),
        ADD_STAT(caEvictRemoteWEFull, "caEvictRemoteWEFull count"),
        ADD_STAT(caEvictLocalCleanShared, "caEvictLocalCleanShared count"),
        ADD_STAT(caEvictRemoteCleanShared, "caEvictRemoteCleanShared count"),
        ADD_STAT(caWriteEvictOrEvictLocal, "Clean CA offers to a local HA"),
        ADD_STAT(caWriteEvictOrEvictRemote, "Clean CA offers to a remote HA"),
        ADD_STAT(haWriteEvictOrEvict, "Clean CA offers processed, including stale offers"),
        ADD_STAT(haWriteEvictOrEvictData, "Complete clean lines received for WriteEvictOrEvict"),
        ADD_STAT(haWriteEvictOrEvictDrop, "WriteEvictOrEvict completed without requesting data"),
        ADD_STAT(haEvictRemoteWBFull, "haEvictRemoteWBFull count"),
        ADD_STAT(haEvictRemoteWEFull, "haEvictRemoteWEFull count"),
        ADD_STAT(haEvictRemoteEvict, "haEvictRemoteEvict count"),
        ADD_STAT(haEvictLocalWBFull, "haEvictLocalWBFull count"),
        ADD_STAT(haEvictLocalWEFull, "haEvictLocalWEFull count"),
        ADD_STAT(haEvictLocalEvict, "haEvictLocalEvict count"),
        ADD_STAT(haEvictPeerAlreadyCached, "haEvictPeerAlreadyCached count"),
        ADD_STAT(haEvictNoOtherSharer, "haEvictNoOtherSharer count"),
        ADD_STAT(haDramReadTotal, "haDramReadTotal count"),
        ADD_STAT(haDramReadLocalReq, "haDramReadLocalReq count"),
        ADD_STAT(haDramReadRemoteReq, "haDramReadRemoteReq count"),
        ADD_STAT(haDctHitTotal, "haDctHitTotal count"),
        ADD_STAT(haDctHitLocalReq, "haDctHitLocalReq count"),
        ADD_STAT(haDctHitRemoteReq, "haDctHitRemoteReq count"),
        ADD_STAT(haDramWriteTotal, "haDramWriteTotal count"),
        ADD_STAT(haDramWriteFromRemoteWB, "haDramWriteFromRemoteWB count"),
        ADD_STAT(haDramWriteFromLocalWB, "haDramWriteFromLocalWB count"),
        ADD_STAT(haPreventableDramMissTotal, "haPreventableDramMissTotal count"),
        ADD_STAT(haPreventableFromRemoteWB, "haPreventableFromRemoteWB count"),
        ADD_STAT(haPreventableFromRemoteWE, "haPreventableFromRemoteWE count"),
        ADD_STAT(haPreventableFromLocalWB, "haPreventableFromLocalWB count"),
        ADD_STAT(haPreventableFromLocalWE, "haPreventableFromLocalWE count"),
        ADD_STAT(haRemoteEvictReusedByHomeDie, "haRemoteEvictReusedByHomeDie count"),
        ADD_STAT(haRemoteEvictReusedByEvictorDie, "haRemoteEvictReusedByEvictorDie count"),
        ADD_STAT(haStashProbeTotal, "haStashProbeTotal count"),
        ADD_STAT(haStashProbeHazardActiveTBE, "haStashProbeHazardActiveTBE count"),
        ADD_STAT(haStashProbeHasInvalidWay, "haStashProbeHasInvalidWay count"),
        ADD_STAT(haStashProbeHasCleanReplicaNoSharer, "haStashProbeHasCleanReplicaNoSharer count"),
        ADD_STAT(haStashProbeHasCleanUniqueNoSharer, "haStashProbeHasCleanUniqueNoSharer count"),
        ADD_STAT(haStashProbeNoSafeSlot, "haStashProbeNoSafeSlot count"),
        ADD_STAT(haStashProbeSumInvalidWays, "haStashProbeSumInvalidWays count"),
        ADD_STAT(haStashProbeSumCleanReplicaNoSharerWays, "haStashProbeSumCleanReplicaNoSharerWays count"),
        ADD_STAT(haDynamicProbes, "Extra cross-die offers sampled in Local mode"),
        ADD_STAT(haDynamicCandidates, "Eligible local-source evictions for cross-die Stash (A)"),
        ADD_STAT(haDynamicOffers, "Cross-die offers selected, including probes"),
        ADD_STAT(haDynamicSystemOffers, "Cross-die offers selected in System mode"),
        ADD_STAT(haDynamicSuppressed, "Cross-die offers suppressed in Local mode"),
        ADD_STAT(haDynamicWindows, "Completed windows of 256 eligible evictions from both dies"),
        ADD_STAT(haDynamicSystemWindows, "Completed windows selecting System-Stash"),
        ADD_STAT(haDynamicLocalWindows, "Completed windows selecting Local-Stash"),
        ADD_STAT(haDynamicEnables, "Window transitions from Local to System"),
        ADD_STAT(haDynamicDisables, "Window transitions from System to Local"),
        ADD_STAT(haDynamicDdrSamples, "Completed DDR reads from HA-local requesters"),
        ADD_STAT(haDynamicDdrTicks, "Total DDR read-to-CompAck ticks"),
        ADD_STAT(haDynamicDctSamples, "Completed remote DCT reads from HA-local requesters"),
        ADD_STAT(haDynamicDctTicks, "Total remote DCT snoop-to-CompAck ticks"),
        ADD_STAT(haDynamicResponses, "Cross-die Stash admission responses"),
        ADD_STAT(haDynamicAcceptedResponses, "Cross-die Stash responses accepting data"),
        ADD_STAT(haDynamicRejectedResponses, "Cross-die Stash responses rejecting data"),
        ADD_STAT(haDynamicResponseTicks, "Total cross-die Stash snoop-to-response ticks"),
        ADD_STAT(haDynamicRemoteSourceCandidates, "Eligible remote-source evictions for Local-Stash (B)"),
        ADD_STAT(haDynamicPressurePass, "Windows with local-source A > 4 * remote-source B"),
        ADD_STAT(haDynamicLatencyPass, "Windows with sufficient samples and DCT faster than DDR"),
        ADD_STAT(haDynamicSystemVotes, "Windows passing both tests before hysteresis"),
        ADD_STAT(haStashEligible, "haStashEligible count"),
        ADD_STAT(haStashSkippedNoStash, "haStashSkippedNoStash count"),
        ADD_STAT(haStashSkippedCooldown, "haStashSkippedCooldown count"),
        ADD_STAT(haStashSentTotal, "haStashSentTotal count"),
        ADD_STAT(haStashSentLocal, "haStashSentLocal count"),
        ADD_STAT(haStashSentCrossDie, "haStashSentCrossDie count"),
        ADD_STAT(haStashSentFromWB, "haStashSentFromWB count"),
        ADD_STAT(haStashSentFromWE, "haStashSentFromWE count"),
        ADD_STAT(haStashApprovedTotal, "haStashApprovedTotal count"),
        ADD_STAT(haStashApprovedLocal, "haStashApprovedLocal count"),
        ADD_STAT(haStashApprovedCrossDie, "haStashApprovedCrossDie count"),
        ADD_STAT(haStashApprovedFromWB, "Approved dirty Stash lines"),
        ADD_STAT(haStashApprovedFromWE, "Approved clean Stash lines"),
        ADD_STAT(haStashApprovedLocalDirty, "Approved dirty Local-Stash lines"),
        ADD_STAT(haStashApprovedLocalClean, "Approved clean Local-Stash lines"),
        ADD_STAT(haStashApprovedCrossDieDirty, "Approved dirty System-Stash lines"),
        ADD_STAT(haStashApprovedCrossDieClean, "Approved clean System-Stash lines"),
        ADD_STAT(haStashRejectedTotal, "haStashRejectedTotal count"),
        ADD_STAT(haStashRejectedLocal, "Rejected Local-Stash offers"),
        ADD_STAT(haStashRejectedCrossDie, "Rejected System-Stash offers"),
        ADD_STAT(haStashRejectedFromWB, "Rejected dirty Stash offers"),
        ADD_STAT(haStashRejectedFromWE, "Rejected clean Stash offers"),
        ADD_STAT(haStashFallbackDramWrite, "haStashFallbackDramWrite count"),
        ADD_STAT(haStashFallbackCleanDrop, "haStashFallbackCleanDrop count"),
        ADD_STAT(haStashSavedDramWrites, "haStashSavedDramWrites count"),
        ADD_STAT(haStashDataLines, "Accepted Stash data lines"),
        ADD_STAT(haStashDataLinesCrossDie, "Accepted cross-die Stash data lines"),
        ADD_STAT(caStashRecvTotal, "caStashRecvTotal count"),
        ADD_STAT(caStashApprovedTotal, "caStashApprovedTotal count"),
        ADD_STAT(caStashApprovedInvalid, "caStashApprovedInvalid count"),
        ADD_STAT(caStashApprovedColdClean, "caStashApprovedColdClean count"),
        ADD_STAT(caStashApprovedColdDirty, "caStashApprovedColdDirty count"),
        ADD_STAT(caStashApprovedL4SelfRepl, "caStashApprovedL4SelfRepl count"),
        ADD_STAT(caStashApprovedNaiveRepl, "caStashApprovedNaiveRepl count"),
        ADD_STAT(caStashRejectedTotal, "caStashRejectedTotal count"),
        ADD_STAT(caStashRejectedPresentOrTBE, "caStashRejectedPresentOrTBE count"),
        ADD_STAT(caStashRejectedSnpTBEReserve, "caStashRejectedSnpTBEReserve count"),
        ADD_STAT(caStashRejectedNoColdOrQuota, "caStashRejectedNoColdOrQuota count"),
        ADD_STAT(caStashDctHits, "caStashDctHits count"),
        ADD_STAT(caStashLocalHits, "caStashLocalHits count"),
        ADD_STAT(caStashReused, "Stashed lines first reused by a local access or data snoop"),
        ADD_STAT(caStashEvictedUsed, "caStashEvictedUsed count"),
        ADD_STAT(caStashEvictedUnused, "caStashEvictedUnused count"),
        ADD_STAT(caStashQuotaUpdates, "caStashQuotaUpdates count"),
        ADD_STAT(caStashQuotaSum, "caStashQuotaSum count"),
        ADD_STAT(haStashCandidates, "Eligible stash candidates by path"),
        ADD_STAT(caStashFills, "Completed stash fills by path"),
        ADD_STAT(caStashFirstDct, "First successful demand DCT by path"),
        ADD_STAT(caStashUnused, "Stash lines removed before a demand DCT by path"),
        ADD_STAT(caStashPending, "Resident stash lines awaiting demand DCT by path"),
        ADD_STAT(caStashLocalUses, "First local use of a stashed line by path"),
        ADD_STAT(haReuseCycleBuckets, "HA preventable miss reuse age in Ruby cycles")
      {
        for (auto *v : {&haStashCandidates, &caStashFills, &caStashFirstDct,
                        &caStashUnused, &caStashPending, &caStashLocalUses}) {
            v->init(2);
            v->subname(0, "local");
            v->subname(1, "cross");
        }
        haReuseCycleBuckets.init(5);
        const char *names[] = {"lt10k", "10k_50k", "50k_200k", "200k_1m", "ge1m"};
        for (int i = 0; i < 5; ++i) haReuseCycleBuckets.subname(i, names[i]);
      }
      void preDumpStats() override {
        statistics::Group::preDumpStats();
        for (unsigned i = 0; i < 2; ++i)
            caStashPending[i] = owner.pending[i];
      }
      void resetStats() override {
        statistics::Group::resetStats();
        owner.clearShadowState();
      }
      CAHAStashStats &owner;
      statistics::Scalar caReadHits;
      statistics::Scalar caReadMisses;
      statistics::Scalar caWriteHits;
      statistics::Scalar caWriteMisses;
      statistics::Scalar caMissLocalHome;
      statistics::Scalar caMissRemoteHome;
      statistics::Scalar caAllocUnique;
      statistics::Scalar caAllocShared;
      statistics::Scalar caEvictLocalWBFull;
      statistics::Scalar caEvictRemoteWBFull;
      statistics::Scalar caEvictLocalWEFull;
      statistics::Scalar caEvictRemoteWEFull;
      statistics::Scalar caEvictLocalCleanShared;
      statistics::Scalar caEvictRemoteCleanShared;
      statistics::Scalar caWriteEvictOrEvictLocal;
      statistics::Scalar caWriteEvictOrEvictRemote;
      statistics::Scalar haWriteEvictOrEvict;
      statistics::Scalar haWriteEvictOrEvictData;
      statistics::Scalar haWriteEvictOrEvictDrop;
      statistics::Scalar haEvictRemoteWBFull;
      statistics::Scalar haEvictRemoteWEFull;
      statistics::Scalar haEvictRemoteEvict;
      statistics::Scalar haEvictLocalWBFull;
      statistics::Scalar haEvictLocalWEFull;
      statistics::Scalar haEvictLocalEvict;
      statistics::Scalar haEvictPeerAlreadyCached;
      statistics::Scalar haEvictNoOtherSharer;
      statistics::Scalar haDramReadTotal;
      statistics::Scalar haDramReadLocalReq;
      statistics::Scalar haDramReadRemoteReq;
      statistics::Scalar haDctHitTotal;
      statistics::Scalar haDctHitLocalReq;
      statistics::Scalar haDctHitRemoteReq;
      statistics::Scalar haDramWriteTotal;
      statistics::Scalar haDramWriteFromRemoteWB;
      statistics::Scalar haDramWriteFromLocalWB;
      statistics::Scalar haPreventableDramMissTotal;
      statistics::Scalar haPreventableFromRemoteWB;
      statistics::Scalar haPreventableFromRemoteWE;
      statistics::Scalar haPreventableFromLocalWB;
      statistics::Scalar haPreventableFromLocalWE;
      statistics::Scalar haRemoteEvictReusedByHomeDie;
      statistics::Scalar haRemoteEvictReusedByEvictorDie;
      statistics::Scalar haStashProbeTotal;
      statistics::Scalar haStashProbeHazardActiveTBE;
      statistics::Scalar haStashProbeHasInvalidWay;
      statistics::Scalar haStashProbeHasCleanReplicaNoSharer;
      statistics::Scalar haStashProbeHasCleanUniqueNoSharer;
      statistics::Scalar haStashProbeNoSafeSlot;
      statistics::Scalar haStashProbeSumInvalidWays;
      statistics::Scalar haStashProbeSumCleanReplicaNoSharerWays;
      statistics::Scalar haDynamicProbes;
      statistics::Scalar haDynamicCandidates;
      statistics::Scalar haDynamicOffers;
      statistics::Scalar haDynamicSystemOffers;
      statistics::Scalar haDynamicSuppressed;
      statistics::Scalar haDynamicWindows;
      statistics::Scalar haDynamicSystemWindows;
      statistics::Scalar haDynamicLocalWindows;
      statistics::Scalar haDynamicEnables;
      statistics::Scalar haDynamicDisables;
      statistics::Scalar haDynamicDdrSamples;
      statistics::Scalar haDynamicDdrTicks;
      statistics::Scalar haDynamicDctSamples;
      statistics::Scalar haDynamicDctTicks;
      statistics::Scalar haDynamicResponses;
      statistics::Scalar haDynamicAcceptedResponses;
      statistics::Scalar haDynamicRejectedResponses;
      statistics::Scalar haDynamicResponseTicks;
      statistics::Scalar haDynamicRemoteSourceCandidates;
      statistics::Scalar haDynamicPressurePass, haDynamicLatencyPass, haDynamicSystemVotes;
      statistics::Scalar haStashEligible, haStashSkippedNoStash, haStashSkippedCooldown;
      statistics::Scalar haStashSentTotal, haStashSentLocal, haStashSentCrossDie;
      statistics::Scalar haStashSentFromWB, haStashSentFromWE;
      statistics::Scalar haStashApprovedTotal, haStashApprovedLocal, haStashApprovedCrossDie;
      statistics::Scalar haStashApprovedFromWB, haStashApprovedFromWE;
      statistics::Scalar haStashApprovedLocalDirty, haStashApprovedLocalClean;
      statistics::Scalar haStashApprovedCrossDieDirty, haStashApprovedCrossDieClean;
      statistics::Scalar haStashRejectedTotal, haStashRejectedLocal, haStashRejectedCrossDie;
      statistics::Scalar haStashRejectedFromWB, haStashRejectedFromWE;
      statistics::Scalar haStashFallbackDramWrite, haStashFallbackCleanDrop;
      statistics::Scalar haStashSavedDramWrites, haStashDataLines, haStashDataLinesCrossDie;
      statistics::Scalar caStashRecvTotal, caStashApprovedTotal;
      statistics::Scalar caStashApprovedInvalid, caStashApprovedColdClean;
      statistics::Scalar caStashApprovedColdDirty, caStashApprovedL4SelfRepl;
      statistics::Scalar caStashApprovedNaiveRepl, caStashRejectedTotal;
      statistics::Scalar caStashRejectedPresentOrTBE, caStashRejectedSnpTBEReserve;
      statistics::Scalar caStashRejectedNoColdOrQuota, caStashDctHits, caStashLocalHits;
      statistics::Scalar caStashReused, caStashEvictedUsed, caStashEvictedUnused;
      statistics::Scalar caStashQuotaUpdates, caStashQuotaSum;
      statistics::Vector haStashCandidates, caStashFills, caStashFirstDct;
      statistics::Vector caStashUnused, caStashPending, caStashLocalUses;
      statistics::Vector haReuseCycleBuckets;
    } stats;

    // Merge only the active counters into cahaStats. Leader vectors are
    // indexed by rank, so swapping the two policies preserves set identity.
    struct CaSdmStats : public statistics::Group {
        SdmMonitor monitor;
        statistics::Scalar sdmGroup0Accesses, sdmGroup1Accesses;
        statistics::Scalar sdmGroup0Misses, sdmGroup1Misses;
        statistics::Scalar sdmSystemStashFills, sdmSystemStashDct;
        statistics::Scalar sdmSystemStashUnused, sdmWindows;
        statistics::Vector sdmBusyPublished;
        statistics::Vector sdmSetAccesses, sdmSetMisses;
        statistics::Vector sdmSetFills, sdmSetDct, sdmSetUnused;

        CaSdmStats(statistics::Group *parent, int sets)
          : statistics::Group(parent),
            ADD_STAT(sdmGroup0Accesses, "Demand reads in leader group 0"),
            ADD_STAT(sdmGroup1Accesses, "Demand reads in leader group 1"),
            ADD_STAT(sdmGroup0Misses, "Demand misses in leader group 0"),
            ADD_STAT(sdmGroup1Misses, "Demand misses in leader group 1"),
            ADD_STAT(sdmSystemStashFills, "Extra fills in System leaders"),
            ADD_STAT(sdmSystemStashDct, "First demand DCTs from System leaders"),
            ADD_STAT(sdmSystemStashUnused, "System leader fills removed before DCT"),
            ADD_STAT(sdmWindows, "Completed CA observation windows"),
            ADD_STAT(sdmBusyPublished, "CA windows publishing each CBusy code"),
            ADD_STAT(sdmSetAccesses, "Local demand reads per leader rank"),
            ADD_STAT(sdmSetMisses, "Local demand misses per leader rank"),
            ADD_STAT(sdmSetFills, "Extra fills per leader rank"),
            ADD_STAT(sdmSetDct, "First demand DCTs per leader rank"),
            ADD_STAT(sdmSetUnused, "Extra fills removed before DCT per leader rank")
        {
            sdmBusyPublished.init(8);
            for (auto *v : {&sdmSetAccesses, &sdmSetMisses, &sdmSetFills,
                            &sdmSetDct, &sdmSetUnused})
                v->init(2 * sets);
        }

        void publish(int window) {
            if (monitor.publish(window)) {
                ++sdmWindows;
                ++sdmBusyPublished[monitor.busy];
            }
        }
    };
    std::optional<CaSdmStats> caSdm;

    struct HaSdmStats : public statistics::Group {
        statistics::Scalar haSdmFollowerCandidates, haSdmFollowerOffers;
        statistics::Scalar haSdmLeaderOffers, haSdmLeaderSuppressed;
        statistics::Scalar haSdmWindows, haSdmVotes, haSdmEnables, haSdmDisables;
        statistics::Vector haSdmResponseBusy, haSdmBusyAtVote;

        HaSdmStats(statistics::Group *parent)
          : statistics::Group(parent),
            ADD_STAT(haSdmFollowerCandidates, "Cross-die follower candidates"),
            ADD_STAT(haSdmFollowerOffers, "Cross-die follower offers"),
            ADD_STAT(haSdmLeaderOffers, "System leader offers"),
            ADD_STAT(haSdmLeaderSuppressed, "Local leader suppressions"),
            ADD_STAT(haSdmWindows, "Windows of 256 cross-die candidates"),
            ADD_STAT(haSdmVotes, "Windows voting System before hysteresis"),
            ADD_STAT(haSdmEnables, "Follower switches to System"),
            ADD_STAT(haSdmDisables, "Follower switches to Local"),
            ADD_STAT(haSdmResponseBusy, "CBusy codes in cross-die responses"),
            ADD_STAT(haSdmBusyAtVote, "Latest CBusy at vote, zero if unknown")
        {
            haSdmResponseBusy.init(8);
            haSdmBusyAtVote.init(8);
        }
    };
    std::optional<HaSdmStats> haSdm;
};
}} // namespace gem5::ruby
#endif
