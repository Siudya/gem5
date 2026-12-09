/* Copyright (c) 2026 DynAMO/Delegato Paper Reproduction */
#ifndef __MEM_RUBY_STRUCTURES_CAHA_STASH_STATS_HH__
#define __MEM_RUBY_STRUCTURES_CAHA_STASH_STATS_HH__
#include "base/statistics.hh"
#include "base/types.hh"
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>
#include "mem/ruby/structures/CacheMemory.hh"
#include "mem/ruby/common/MachineID.hh"
#include "mem/ruby/common/IntVec.hh"
#include "mem/ruby/slicc_interface/AbstractCacheEntry.hh"
namespace gem5 { namespace ruby {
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
                   const IntVec &nodeIdToChiplet, MachineType cacheType,
                   const EntryT *, StateT cleanShared, StateT cleanUnique)
        : nodeIdToChiplet(nodeIdToChiplet), cacheType(cacheType),
          stats(parent, *this)
    {
        if (isCA && chipletId >= 0 && sliceId >= 0) {
            registeredProbeKey = makeKey(chipletId, sliceId);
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
        if (registeredProbeKey) probeRegistry().erase(*registeredProbeKey);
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
    void clearShadowState() { evictShadow.clear(); }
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
            if (localHome) ++stats.caEvictLocalWEFull;
            else ++stats.caEvictRemoteWEFull;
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
    std::unordered_map<Addr, EvictRecord> evictShadow;
    std::optional<int> registeredProbeKey;
    const IntVec &nodeIdToChiplet;
    const MachineType cacheType;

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
        ADD_STAT(haReuseCycleBuckets, "HA preventable miss reuse age in Ruby cycles")
      {
        haReuseCycleBuckets.init(5);
        const char *names[] = {"lt10k", "10k_50k", "50k_200k", "200k_1m", "ge1m"};
        for (int i = 0; i < 5; ++i) haReuseCycleBuckets.subname(i, names[i]);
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
      statistics::Vector haReuseCycleBuckets;
    } stats;
};
}} // namespace gem5::ruby
#endif
