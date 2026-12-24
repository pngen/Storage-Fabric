// Contract tests: what a reader gets back is what was committed, a copy that is
// damaged protects nothing, a failed step leaves nothing behind, and a recovery
// binds every placement to the backend that holds its bytes.
// `test_contract --only <case>` runs one case.

#include "storagefabric/core/net.h"
#include "storagefabric/core/persist.h"
#include "storagefabric/core/runtime.h"
#include "storagefabric/storage/local_backend.h"
#include "storagefabric/storage/synthetic_backend.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace storagefabric;

namespace {

int g_failed = 0;
#define EXPECT(cond)                                                                            \
    do {                                                                                        \
        if (!(cond)) { ++g_failed; std::printf("    FAIL line %d: %s\n", __LINE__, #cond); }    \
    } while (0)
#define NEED(cond)                                                                              \
    do {                                                                                        \
        if (!(cond)) { ++g_failed; std::printf("    FAIL line %d: %s\n", __LINE__, #cond); return; } \
    } while (0)

// One directory per run, removed at the end of each case.
struct Workspace {
    std::filesystem::path root;
    Workspace() {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        root = std::filesystem::temp_directory_path() / ("sfb-contract-" + std::to_string(nonce));
        std::filesystem::create_directories(root);
    }
    ~Workspace() { std::error_code ec; std::filesystem::remove_all(root, ec); }
    std::filesystem::path operator/(const std::string& leaf) const { return root / leaf; }
};

AuthorityEnvelope authority(std::uint64_t epoch = 1, std::uint64_t boot = 100, std::uint64_t generation = 1) {
    AuthorityEnvelope a;
    a.epoch = CoordinatorEpoch(epoch);
    a.boot = WorkerBootId(boot);
    a.worker = WorkerId(7);
    a.generation = AuthorityGeneration(generation);
    a.origin = AuthorityOrigin::RUNNER;
    return a;
}

Bytes content(std::size_t n, unsigned seed) {
    Bytes b(n);
    for (std::size_t i = 0; i < n; ++i) b[i] = static_cast<std::uint8_t>((i * 31 + seed + i / 251) & 0xFF);
    return b;
}
ByteSpan span(const Bytes& b) { return ByteSpan(b.data(), b.size()); }

ObjectDescriptor define(StorageFabric& sf, const Bytes& data) {
    auto r = sf.define_object(ObjectKind::CHECKPOINT, data.size(), span(data), sf.authority(), DurabilityRequirement{});
    return r.ok() ? r.value() : ObjectDescriptor{};
}

PublishOptions no_sharing() { PublishOptions o; o.dedupe = false; return o; }

std::vector<std::filesystem::path> blob_files(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(root / "objects" / "blobs", ec)) out.push_back(e.path());
    std::sort(out.begin(), out.end());
    return out;
}

void damage(const std::filesystem::path& root) {
    for (const auto& p : blob_files(root)) {
        std::fstream f(p, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(3);
        f.put(static_cast<char>(0xEE));
        f.put(static_cast<char>(0x11));
    }
}

struct Pair {
    Workspace ws;
    StorageFabric sf;
    StorageBackendId a, b;
    Pair() {
        sf.set_authority(authority());
        a = sf.register_local_backend("a", ws / "a").value();
        b = sf.register_local_backend("b", ws / "b").value();
    }
};

PlacementRecord record(const StorageFabric& sf, PlacementId id) {
    for (const auto& p : sf.placements()) if (p.id == id) return p;
    return PlacementRecord{};
}

// ---- reading ----

void read_refuses_damaged_bytes() {
    Pair t;
    const Bytes data = content(4096, 1);
    const auto obj = define(t.sf, data);
    NEED(t.sf.publish_to(obj, span(data), t.a, PublishOptions{}).ok());
    damage(t.ws / "a");
    const auto r = t.sf.read(obj.id);
    EXPECT(r.failed());
    EXPECT(r.error_code() == StatusCode::DigestMismatch);
    EXPECT(t.sf.accounting().integrity_failures == 1);
    EXPECT(t.sf.accounting().active_reads == 0);
}

void read_continues_with_an_intact_copy() {
    Pair t;
    const Bytes data = content(4096, 1);
    const auto obj = define(t.sf, data);
    const auto p = t.sf.publish_to(obj, span(data), t.a, PublishOptions{});
    NEED(p.ok());
    NEED(t.sf.replicate(p.value(), t.b, PublishOptions{}).ok());
    std::filesystem::remove_all(t.ws / "a" / "objects" / "blobs");
    const auto r = t.sf.read(obj.id);
    EXPECT(r.ok() && r.value() == data);
    EXPECT(t.sf.accounting().active_reads == 0);
}

void damaged_copy_does_not_protect_the_object() {
    Pair t;
    const Bytes data = content(4096, 1);
    const auto obj = define(t.sf, data);
    const auto p = t.sf.publish_to(obj, span(data), t.a, PublishOptions{});
    NEED(p.ok());
    const auto q = t.sf.replicate(p.value(), t.b, PublishOptions{});
    NEED(q.ok());
    damage(t.ws / "a");
    const auto v = t.sf.verify(p.value().id);
    NEED(v.ok());
    EXPECT(!v.value().ok);
    // The copy on b is the only good one now.
    EXPECT(!t.sf.can_evict(q.value().id).allowed);
    const auto r = t.sf.read(obj.id);
    EXPECT(r.ok() && r.value() == data);
    // The damaged one can go.
    const auto e = t.sf.evict(p.value().id);
    EXPECT(e.ok() && e.value().allowed);
}

void damaged_blob_is_not_shared() {
    Pair t;
    const Bytes data = content(4096, 1);
    const auto first = define(t.sf, data);
    NEED(t.sf.publish_to(first, span(data), t.a, PublishOptions{}).ok());
    damage(t.ws / "a");
    const auto second = define(t.sf, data);
    EXPECT(t.sf.publish_to(second, span(data), t.a, PublishOptions{}).ok());
    const auto r = t.sf.read(second.id);
    EXPECT(r.ok() && r.value() == data);
}

void placement_of_another_object_is_not_read() {
    Pair t;
    const Bytes one = content(512, 1), two = content(512, 2);
    const auto x = define(t.sf, one), y = define(t.sf, two);
    NEED(t.sf.publish_to(x, span(one), t.a, PublishOptions{}).ok());
    const auto py = t.sf.publish_to(y, span(two), t.a, PublishOptions{});
    NEED(py.ok());
    EXPECT(t.sf.read(x.id, py.value().id).failed());
}

void stale_copy_is_no_source() {
    Pair t;
    const Bytes data = content(512, 1);
    const auto obj = define(t.sf, data);
    const auto p = t.sf.publish_to(obj, span(data), t.a, PublishOptions{});
    NEED(p.ok());
    NEED(t.sf.move(p.value(), t.b, PublishOptions{}).ok());
    EXPECT(t.sf.read(obj.id, p.value().id).failed());
    EXPECT(t.sf.replicate(p.value(), t.b, PublishOptions{}).failed());
}

void evicted_placement_is_not_revived() {
    Pair t;
    const Bytes data = content(512, 1);
    const auto x = define(t.sf, data), y = define(t.sf, data);
    const auto px = t.sf.publish_to(x, span(data), t.a, PublishOptions{});
    NEED(px.ok());
    NEED(t.sf.publish_to(y, span(data), t.a, PublishOptions{}).ok());   // shares the blob of x.
    NEED(t.sf.replicate(px.value(), t.b, PublishOptions{}).ok());
    NEED(t.sf.evict(px.value().id).value().allowed);
    EXPECT(t.sf.move(px.value(), t.b, PublishOptions{}).failed());
    EXPECT(record(t.sf, px.value().id).lifecycle == PlacementLifecycle::EVICTED);
    (void)t.sf.evict(px.value().id);
    const auto r = t.sf.read(y.id);
    EXPECT(r.ok() && r.value() == data);
    EXPECT(t.sf.verify(px.value().id).failed());
}

// ---- publication ----

void publication_needs_the_objects_content() {
    Pair t;
    const Bytes data = content(512, 1), other = content(512, 2);
    const auto obj = define(t.sf, data);
    EXPECT(t.sf.publish_to(obj, span(other), t.a, PublishOptions{}).failed());
    ObjectDescriptor altered = obj;
    altered.digest = ContentDigest::of(span(other));
    EXPECT(t.sf.publish_to(altered, span(other), t.a, PublishOptions{}).failed());
    ObjectDescriptor stale = obj;
    stale.generation = ObjectGeneration(9);
    EXPECT(t.sf.publish_to(stale, span(data), t.a, PublishOptions{}).failed());
    EXPECT(t.sf.placement_count() == 0);
    EXPECT(blob_files(t.ws / "a").empty());
    EXPECT(t.sf.publish_to(obj, span(data), t.a, PublishOptions{}).ok());
}

void failed_publication_leaves_nothing() {
    StorageFabric sf;
    sf.set_authority(authority());
    SyntheticProfile prof;
    prof.total_bytes = prof.free_bytes = 4096;
    const auto id = sf.register_synthetic_backend("small", prof);
    NEED(id.ok());
    const Bytes filler(3000, 9);
    NEED(sf.backend(id.value())->put(span(filler), "filler").ok());
    const Bytes data = content(2048, 1);
    const auto obj = define(sf, data);
    PublishOptions chunks; chunks.chunk_size = 512;   // two chunks fit, the third does not.
    EXPECT(sf.publish_to(obj, span(data), id.value(), chunks).failed());
    EXPECT(sf.backend(id.value())->enumerate().value().size() == 1);
    const AccountingTotals a = sf.accounting();
    EXPECT(a.physical_blobs == 0);
    EXPECT(a.physical_bytes == 0);
    EXPECT(a.reserved_bytes == 0);
    EXPECT(a.manifests == 0);
    EXPECT(a.is_consistent());
}

void totals_are_bytes_and_exact() {
    Pair t;
    const Bytes data = content(1000, 1);
    std::vector<PlacementRecord> p;
    for (int i = 0; i < 3; ++i) {
        const auto obj = define(t.sf, data);
        const auto r = t.sf.publish_to(obj, span(data), t.a, PublishOptions{});
        NEED(r.ok());
        p.push_back(r.value());
    }
    AccountingTotals a = t.sf.accounting();
    EXPECT(a.committed_bytes == 3000);
    EXPECT(a.reserved_bytes == 0);
    EXPECT(a.physical_bytes == 1000);
    EXPECT(a.deduplicated_bytes == 2000);
    EXPECT(a.is_consistent());
    NEED(t.sf.move(p[0], t.b, PublishOptions{}).ok());
    NEED(t.sf.evict(p[0].id).value().allowed);
    a = t.sf.accounting();
    EXPECT(a.evicted_bytes == 1000);
    EXPECT(a.committed_bytes == 3000);
    EXPECT(a.physical_blobs == 2);
    EXPECT(a.active_placements == 3);
    EXPECT(a.replicas == 3);
    EXPECT(a.is_consistent());
}

void replicas_are_separate_copies() {
    Pair t;
    const Bytes data = content(1000, 1);
    const auto obj = define(t.sf, data);
    const auto p = t.sf.publish_to(obj, span(data), t.a, PublishOptions{});
    NEED(p.ok());
    NEED(t.sf.replicate(p.value(), t.a, PublishOptions{}).ok());
    EXPECT(blob_files(t.ws / "a").size() == 2);
}

void moved_from_copy_adds_no_failure_domain() {
    StorageFabric sf;
    sf.set_authority(authority());
    SyntheticProfile x, y;
    x.failure_domain = "x"; y.failure_domain = "y";
    const auto bx = sf.register_synthetic_backend("x", x), by = sf.register_synthetic_backend("y", y);
    const Bytes data = content(100, 1);
    const auto obj = define(sf, data);
    const auto p = sf.publish_to(obj, span(data), bx.value(), PublishOptions{});
    NEED(p.ok());
    NEED(sf.move(p.value(), by.value(), PublishOptions{}).ok());
    EXPECT(sf.replica_sets().front().distinct_failure_domains == 1);
}

// ---- authority ----

void accepted_epoch_fences_older_ones() {
    Pair t;
    const Bytes data = content(100, 1);
    const auto obj = define(t.sf, data);
    PublishOptions o; o.authority = authority(5);
    NEED(t.sf.publish_to(obj, span(data), t.a, o).ok());
    o.authority = authority(3, 100, 999);
    const auto late = t.sf.publish_to(obj, span(data), t.b, o);
    EXPECT(late.failed());
    EXPECT(late.error_code() == StatusCode::StaleAuthority);
}

void stale_writer_defines_nothing() {
    Pair t;
    t.sf.set_authority(authority(5));
    const Bytes data = content(100, 1);
    const auto r = t.sf.define_object(ObjectKind::TENSOR, data.size(), span(data), authority(2), DurabilityRequirement{});
    EXPECT(r.failed());
    EXPECT(t.sf.object_count() == 0);
}

void unknown_object_kind_is_refused() {
    Pair t;
    const Bytes data = content(100, 1);
    EXPECT(t.sf.define_object(static_cast<ObjectKind>(77), data.size(), span(data), authority(), DurabilityRequirement{}).failed());
}

// ---- planning ----

void plan_knows_what_is_left_and_who_is_up() {
    StorageFabric sf;
    sf.set_authority(authority());
    SyntheticProfile fast, slow;
    fast.total_bytes = fast.free_bytes = 1500; fast.write_bps = 1e9;
    slow.total_bytes = slow.free_bytes = 1500; slow.write_bps = 1e6;
    const auto f = sf.register_synthetic_backend("fast", fast), s = sf.register_synthetic_backend("slow", slow);
    const Bytes one = content(1000, 1), two = content(1000, 2), three = content(100, 3);
    const auto p1 = sf.publish(define(sf, one), span(one), PublishOptions{});
    NEED(p1.ok());
    EXPECT(p1.value().backend == f.value());
    const auto p2 = sf.publish(define(sf, two), span(two), PublishOptions{});
    EXPECT(p2.ok() && p2.value().backend == s.value());
    static_cast<SyntheticBackend*>(sf.backend(s.value()))->set_health(Health::UNAVAILABLE, false, true);
    const auto req = sf.make_plan_request(define(sf, three), 1);
    for (const auto& c : req.candidates) EXPECT((c.health == Health::UNAVAILABLE) == (c.backend == s.value()));
}

void unknown_speed_is_not_a_measurement() {
    Pair t;
    const Bytes data = content(100, 1);
    const auto sp = t.sf.plan(t.sf.make_plan_request(define(t.sf, data), 1));
    NEED(sp.selected.has_value());
    for (const auto& f : sp.selected->factors) {
        if (f.name == "read_latency" || f.name == "write_bandwidth") {
            EXPECT(f.origin == PlanFactorOrigin::UNKNOWN);
            EXPECT(f.value == f.weight * 0.5);
        }
    }
}

TierCandidate candidate(int id, const char* domain) {
    TierCandidate c;
    c.backend = StorageBackendId(id); c.tier = StorageTierId(id);
    c.free_bytes = c.total_bytes = 1000000; c.capacity_unknown = false;
    c.read_latency_s = 1e-4; c.write_bps = 1e8;
    c.health = Health::HEALTHY; c.persistent = true; c.failure_domain = domain;
    c.provenance = MeasurementKind::MEASURED;
    return c;
}

void replica_targets_can_hold_a_copy() {
    PlanRequest req;
    req.object = ObjectId(1); req.logical_size = 1000; req.required_replicas = 2;
    TierCandidate full = candidate(1, "x"); full.free_bytes = 10;
    req.candidates = {full, candidate(2, "y"), candidate(3, "z")};
    const StoragePlan sp = plan(req);
    NEED(sp.replica_targets.size() == 2);
    EXPECT(sp.replica_targets[0].backend != StorageBackendId(1));
    EXPECT(sp.replica_targets[1].backend != StorageBackendId(1));
}

void empty_generic_object_is_not_planned() {
    PlanRequest req;
    req.object = ObjectId(1); req.logical_size = 0; req.kind = ObjectKind::GENERIC_AI_STATE;
    req.candidates = {candidate(1, "x")};
    const StoragePlan sp = plan(req);
    EXPECT(!sp.feasible);
    EXPECT(!sp.selected.has_value());
}

void unknown_capacity_can_be_reserved() {
    ReservationLedger ledger;
    BackendCapacity cap; cap.unknown = true;
    ledger.register_backend(StorageBackendId(1), cap);
    EXPECT(ledger.reserve(StorageBackendId(1), 100, ReservationGeneration(1), WorkerId(1)).ok());
}

// ---- saving and recovering ----

void failed_save_is_reported() {
    Pair t;
    std::filesystem::create_directories(t.ws / "meta" / "occupied");   // a directory cannot be replaced.
    EXPECT(t.sf.save(t.ws / "meta").failed());
}

void saves_do_not_share_a_temporary_file() {
    Pair t;
    std::filesystem::create_directories(t.ws / "meta.tmp");
    EXPECT(t.sf.save(t.ws / "meta").ok());
    EXPECT(t.sf.save(t.ws / "meta").ok());
}

MetadataSnapshot load(const std::filesystem::path& p, PersistResult& r) {
    std::ifstream in(p, std::ios::binary);
    const Bytes b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    MetadataSnapshot s;
    r = deserialize_snapshot(span(b), s);
    return s;
}

void saved_state_is_in_order() {
    Pair t;
    for (unsigned i = 0; i < 60; ++i) define(t.sf, content(64, i));
    NEED(t.sf.save(t.ws / "meta").ok());
    PersistResult r;
    const MetadataSnapshot s = load(t.ws / "meta", r);
    NEED(r.ok && s.objects.size() == 60);
    for (std::size_t i = 1; i < s.objects.size(); ++i) EXPECT(s.objects[i - 1].id < s.objects[i].id);
}

struct Saved {
    Pair t;
    Bytes data = content(2048, 4);
    ObjectDescriptor obj;
    PlacementId placement;
    std::filesystem::path meta;
    Saved() {
        obj = define(t.sf, data);
        placement = t.sf.publish_to(obj, span(data), t.b, PublishOptions{}).value().id;
        meta = t.ws / "meta";
        (void)t.sf.save(meta);
    }
};

void backends_are_matched_by_name() {
    Saved s;
    StorageFabric sf;   // only b comes back, and is registered first.
    NEED(sf.register_local_backend("b", s.t.ws / "b").ok());
    NEED(sf.recover(s.meta).ok());
    const auto r = sf.read(s.obj.id);
    EXPECT(r.ok() && r.value() == s.data);
    // Another backend never takes the place of the missing one.
    StorageFabric other;
    NEED(other.register_local_backend("c", s.t.ws / "c").ok());
    NEED(other.register_local_backend("d", s.t.ws / "d").ok());
    NEED(other.recover(s.meta).ok());
    EXPECT(other.backend(record(other, s.placement).backend) == nullptr);
    EXPECT(other.explain_placement(s.obj.id).find("authoritative") != std::string::npos);
}

void backend_registered_after_recovery_is_the_same_one() {
    Saved s;
    StorageFabric sf;
    NEED(sf.recover(s.meta).ok());
    EXPECT(sf.read(s.obj.id).failed());
    NEED(sf.register_local_backend("b", s.t.ws / "b").ok());
    const auto r = sf.read(s.obj.id);
    EXPECT(r.ok() && r.value() == s.data);
}

void recovery_needs_an_empty_runtime() {
    Saved s;
    EXPECT(s.t.sf.recover(s.meta).failed());
    const auto r = s.t.sf.read(s.obj.id);
    EXPECT(r.ok() && r.value() == s.data);
}

void recovered_state_is_exact() {
    Saved s;
    StorageFabric sf;
    const auto a = sf.register_local_backend("a", s.t.ws / "a");
    NEED(a.ok() && sf.register_local_backend("b", s.t.ws / "b").ok());
    NEED(sf.recover(s.meta).ok());
    EXPECT(sf.accounting().is_consistent());
    EXPECT(sf.accounting().committed_bytes == s.data.size());
    EXPECT(record(sf, s.placement).freshness == Freshness::REVALIDATION_REQUIRED);
    NEED(sf.verify(s.placement).ok());
    EXPECT(record(sf, s.placement).freshness == Freshness::CURRENT);
    NEED(sf.move(record(sf, s.placement), a.value(), PublishOptions{}).ok());
    NEED(sf.evict(s.placement).value().allowed);
    EXPECT(blob_files(s.t.ws / "b").empty());
}

void recovery_never_goes_back_to_an_older_epoch() {
    Saved s;
    StorageFabric sf;
    sf.set_authority(authority(10));
    NEED(sf.recover(s.meta).ok());
    EXPECT(sf.authority().epoch == CoordinatorEpoch(11));
}

void unrecovered_blobs_are_not_overwritten() {
    Saved s;
    {
        StorageFabric early;   // publishes before anyone recovered the old state.
        early.set_authority(authority(2));
        const auto b = early.register_local_backend("b", s.t.ws / "b");
        NEED(b.ok());
        const Bytes fresh = content(2048, 99);
        NEED(early.publish_to(define(early, fresh), span(fresh), b.value(), PublishOptions{}).ok());
    }
    StorageFabric sf;
    NEED(sf.register_local_backend("b", s.t.ws / "b").ok());
    NEED(sf.recover(s.meta).ok());
    const auto r = sf.read(s.obj.id);
    EXPECT(r.ok() && r.value() == s.data);
}

bool loads(const MetadataSnapshot& s, StatusCode& code) {
    Bytes b;
    MetadataSnapshot out;
    if (!serialize_snapshot(s, b).ok) return false;
    const PersistResult r = deserialize_snapshot(span(b), out);
    code = r.code;
    return r.ok;
}

void undefined_values_are_refused() {
    Saved s;
    PersistResult r;
    const MetadataSnapshot good = load(s.meta, r);
    NEED(r.ok && good.objects.size() == 1 && good.placements.size() == 1);
    StatusCode code{};
    EXPECT(loads(good, code));
    MetadataSnapshot x = good; x.placements[0].lifecycle = static_cast<PlacementLifecycle>(200);
    EXPECT(!loads(x, code));
    x = good; x.placements[0].freshness = static_cast<Freshness>(9);
    EXPECT(!loads(x, code));
    x = good; x.objects[0].retention = static_cast<RetentionPolicy>(99);
    EXPECT(!loads(x, code));
    x = good; x.objects[0].provenance.origin = static_cast<AuthorityOrigin>(60);
    EXPECT(!loads(x, code));
}

void inconsistent_states_are_refused() {
    Saved s;
    PersistResult r;
    const MetadataSnapshot good = load(s.meta, r);
    NEED(r.ok);
    StatusCode code{};
    MetadataSnapshot x = good; x.placements[0].object_generation = ObjectGeneration(7);
    EXPECT(!loads(x, code));
    EXPECT(code == StatusCode::StaleGeneration);
    x = good; x.backends.push_back(x.backends[0]);
    EXPECT(!loads(x, code));
    // Placement and manifest of different objects: readable, but not recoverable.
    x = good; x.manifests[0].object = ObjectId(500);
    Bytes b;
    NEED(serialize_snapshot(x, b).ok);
    { std::ofstream out(s.t.ws / "odd", std::ios::binary); out.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size())); }
    StorageFabric sf;
    EXPECT(sf.recover(s.t.ws / "odd").failed());
    EXPECT(sf.object_count() == 0);
}

void semantic_digest_of_a_blob_is_its_own() {
    MetadataSnapshot s;
    s.epoch = CoordinatorEpoch(4);
    Bytes b;
    const PersistResult r = serialize_snapshot(s, b);
    NEED(r.ok);
    EXPECT(semantic_digest_of(span(b)) == r.semantic_digest);
}

// ---- backends ----

void reserved_names_are_no_keys() {
    for (const char* key : {"NUL", "nul", "blobs/CON", "COM1.txt", "a:b", "a/b:c", "x.", "x ", "a*", "a\tb"}) {
        EXPECT(validate_governed_key(key).failed());
    }
    for (const char* key : {"blobs/blob-1", "console", "COM10", ".hidden", "a.b.c"}) EXPECT(validate_governed_key(key).ok());
}

void interrupted_put_is_not_an_object() {
    Pair t;
    const Bytes data = content(64, 1);
    NEED(t.sf.backend(t.a)->put(span(data), "blobs/kept").ok());
    std::ofstream(t.ws / "a" / "objects" / "blobs" / ".blob-9.tmp.0") << "half";
    const auto keys = t.sf.backend(t.a)->enumerate();
    EXPECT(keys.ok() && keys.value().size() == 1);
}

void unusable_root_is_refused() {
    Workspace ws;
    std::ofstream(ws / "file") << "not a directory";
    StorageFabric sf;
    EXPECT(sf.register_local_backend("x", ws / "file").failed());
}

void synthetic_backend_fills_up() {
    BackendDescriptor d; d.id = StorageBackendId(1);
    SyntheticProfile p; p.total_bytes = 1000; p.free_bytes = 300;
    SyntheticBackend b(d, StorageTier{}, p);
    const Bytes data(200, 1);
    NEED(b.put(span(data), "one").ok());
    EXPECT(b.query_capacity().value().free_bytes == 100);
    EXPECT(b.put(span(data), "two").failed());
    b.advance_generation();
    EXPECT(b.descriptor().generation == BackendGeneration(1));
}

// ---- transport ----

void chosen_port_is_reported() {
    TcpListener l;
    NEED(l.listen("127.0.0.1", 0).ok());
    EXPECT(l.port() != 0);
}

void unknown_host_is_an_error() {
    TcpListener l;
    EXPECT(l.listen("no host has this name", 0).failed());
    TcpChannel c;
    const Status s = c.connect("no host has this name", 9);
    EXPECT(s.failed());
    EXPECT(s.code() == StatusCode::InvalidArgument);
}

void last_frame_arrives_before_the_close() {
    // The port is chosen here so that the case also runs without port 0 support.
    TcpListener l;
    std::uint16_t port = 0;
    for (std::uint16_t p = 47310; p < 47390 && port == 0; ++p) if (l.listen("127.0.0.1", p).ok()) port = p;
    NEED(port != 0);
    TcpChannel client;
    NEED(client.connect("127.0.0.1", port).ok());
    {
        auto server = l.accept();
        NEED(server.ok());
        Frame f; f.kind = WireMessageKind::ERROR; f.payload = content(2000, 3);
        NEED(server.value().send_frame(f).ok());
    }   // closed at once.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto got = client.recv_frame();
    EXPECT(got.ok() && got.value().payload == content(2000, 3));
}

// ---- explanations ----

void explanations_state_what_is() {
    Pair t;
    const Bytes data = content(100, 1);
    const auto obj = define(t.sf, data);
    const auto p = t.sf.publish_to(obj, span(data), t.a, PublishOptions{});
    NEED(p.ok());
    EXPECT(t.sf.explain_placement(obj.id).find("latency") == std::string::npos);   // nobody measured one.
    const auto q = t.sf.move(p.value(), t.b, no_sharing());
    NEED(q.ok());
    EXPECT(t.sf.explain_placement(obj.id).find("on backend " + t.b.str()) != std::string::npos);
    EXPECT(t.sf.explain_read_source(p.value().id).find("authoritative AVAILABLE") == std::string::npos);
}

struct Case { const char* name; void (*fn)(); };
#define CASE(NAME) Case{#NAME, NAME}
const Case cases[] = {
    CASE(read_refuses_damaged_bytes),
    CASE(read_continues_with_an_intact_copy),
    CASE(damaged_copy_does_not_protect_the_object),
    CASE(damaged_blob_is_not_shared),
    CASE(placement_of_another_object_is_not_read),
    CASE(stale_copy_is_no_source),
    CASE(evicted_placement_is_not_revived),
    CASE(publication_needs_the_objects_content),
    CASE(failed_publication_leaves_nothing),
    CASE(totals_are_bytes_and_exact),
    CASE(replicas_are_separate_copies),
    CASE(moved_from_copy_adds_no_failure_domain),
    CASE(accepted_epoch_fences_older_ones),
    CASE(stale_writer_defines_nothing),
    CASE(unknown_object_kind_is_refused),
    CASE(plan_knows_what_is_left_and_who_is_up),
    CASE(unknown_speed_is_not_a_measurement),
    CASE(replica_targets_can_hold_a_copy),
    CASE(empty_generic_object_is_not_planned),
    CASE(unknown_capacity_can_be_reserved),
    CASE(failed_save_is_reported),
    CASE(saves_do_not_share_a_temporary_file),
    CASE(saved_state_is_in_order),
    CASE(backends_are_matched_by_name),
    CASE(backend_registered_after_recovery_is_the_same_one),
    CASE(recovery_needs_an_empty_runtime),
    CASE(recovered_state_is_exact),
    CASE(recovery_never_goes_back_to_an_older_epoch),
    CASE(unrecovered_blobs_are_not_overwritten),
    CASE(undefined_values_are_refused),
    CASE(inconsistent_states_are_refused),
    CASE(semantic_digest_of_a_blob_is_its_own),
    CASE(reserved_names_are_no_keys),
    CASE(interrupted_put_is_not_an_object),
    CASE(unusable_root_is_refused),
    CASE(synthetic_backend_fills_up),
    CASE(chosen_port_is_reported),
    CASE(unknown_host_is_an_error),
    CASE(last_frame_arrives_before_the_close),
    CASE(explanations_state_what_is),
};

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string only = argc == 3 && std::string(argv[1]) == "--only" ? argv[2] : "";
    int ran = 0;
    for (const Case& c : cases) {
        if (!only.empty() && only != c.name) continue;
        const int before = g_failed;
        std::printf("RUN  %s\n", c.name);
        c.fn();
        std::printf("%s %s\n", g_failed == before ? "PASS" : "FAIL", c.name);
        ++ran;
    }
    std::printf("%d case(s) run, %d failed check(s)\n", ran, g_failed);
    return ran != 0 && g_failed == 0 ? 0 : 1;
}
