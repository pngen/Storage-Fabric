#include "storagefabric/core/runtime.h"
#include "storagefabric/storage/local_backend.h"
#include "storagefabric/storage/synthetic_backend.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace storagefabric {

namespace {

std::string blob_key(const BlobId& id) { return "blobs/blob-" + id.str(); }

std::uint64_t worker_boot_nonce() {
    using namespace std::chrono;
    const auto now = duration_cast<nanoseconds>(high_resolution_clock::now().time_since_epoch()).count();
    return static_cast<std::uint64_t>(now) & 0xFFFFFFFFFFFFFFull;
}

ContentDigest compute_manifest_digest(const Manifest& m) {
    Sha256 h;
    auto push = [&](ByteSpan b) { h.update(b); };
    auto push_u64 = [&](std::uint64_t v) { std::uint8_t buf[8]; for (int i=0;i<8;++i) buf[i] = static_cast<std::uint8_t>((v >> (8*i)) & 0xFF); push(ByteSpan(buf,8)); };
    auto push_u32 = [&](std::uint32_t v) { std::uint8_t buf[4]; for (int i=0;i<4;++i) buf[i] = static_cast<std::uint8_t>((v >> (8*i)) & 0xFF); push(ByteSpan(buf,4)); };
    auto push_str = [&](const std::string& s) { push_u32(static_cast<std::uint32_t>(s.size())); push(ByteSpan(reinterpret_cast<const std::uint8_t*>(s.data()), s.size())); };
    push_str("SFB-MANIFEST-v1");
    push_u64(m.object.value());
    push_u64(m.object_generation.value());
    push_u64(m.total_logical_length);
    // chunks are sorted deterministically
    for (const auto& c : m.chunks) {
        push_u64(c.id.value());
        push_u64(c.offset);
        push_u64(c.logical_length);
        push_u64(c.physical_length);
        push(ByteSpan(c.digest.bytes.data(), 32));
        push_u64(c.blob.value());
    }
    Bytes d = h.finish();
    ContentDigest out;
    std::memcpy(out.bytes.data(), d.data(), 32);
    return out;
}

// A replica set's authoritative count and failure domains cover only its
// authoritative replicas (a moved-from copy stays listed but is not one).
void refresh_replica_counts(ReplicaSet& rs) {
    rs.actual = static_cast<std::uint32_t>(rs.replicas.size());
    std::uint32_t auth = 0;
    std::set<std::string> domains;
    for (const auto& rp : rs.replicas) {
        if (!rp.authoritative) continue;
        ++auth;
        domains.insert(rp.failure_domain);
    }
    rs.authoritative_replicas = auth;
    rs.distinct_failure_domains = static_cast<std::uint32_t>(domains.size());
    rs.state = rs.compute_state();
}

// Withdraws one replica: it no longer counts toward durability.
void withdraw_replica(ReplicaSet& rs, ReplicaId id, ReplicaState state) {
    for (auto& rp : rs.replicas) {
        if (rp.id == id) { rp.authoritative = false; rp.state = state; }
    }
    refresh_replica_counts(rs);
}

// Reads all chunks of a placement in order. The caller checks the digest.
Result<Bytes> load_chunks(const StorageBackend& backend, const Manifest& man) {
    Bytes out;
    out.reserve(static_cast<std::size_t>(man.total_logical_length));
    for (const auto& c : man.chunks) {
        auto rb = backend.read(blob_key(c.blob));
        if (rb.failed()) return Result<Bytes>::failure(rb.error_code(), "chunk read failed: " + rb.error_message());
        out.insert(out.end(), rb.value().begin(), rb.value().end());
    }
    return out;
}

bool holds_digest(const StorageBackend& backend, BlobId blob, const ContentDigest& digest) {
    const auto stored = backend.read(blob_key(blob));
    return stored.ok() && ContentDigest::of(ByteSpan(stored.value().data(), stored.value().size())) == digest;
}

// The number of a "blobs/blob-<n>" key, or 0.
std::uint64_t blob_number(const std::string& key) {
    static const std::string prefix = "blobs/blob-";
    if (key.compare(0, prefix.size(), prefix) != 0) return 0;
    std::uint64_t n = 0;
    const char* end = key.data() + key.size();
    const auto res = std::from_chars(key.data() + prefix.size(), end, n);
    return res.ec == std::errc() && res.ptr == end ? n : 0;
}

// Writes the file next to `path`, flushes it to the device, and then puts it in
// the place of the old one in a single step. On failure the old file is intact.
Status replace_file(const std::filesystem::path& path, const Bytes& data) {
    static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
    const std::uint64_t process = GetCurrentProcessId();
#else
    const std::uint64_t process = static_cast<std::uint64_t>(::getpid());
#endif
    std::filesystem::path tmp = path;
    tmp += "." + std::to_string(process) + "-" + std::to_string(++counter) + ".tmp";
#ifdef _WIN32
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return Status(StatusCode::IoError, "cannot open metadata temp file");
    bool ok = true;
    for (std::size_t done = 0; ok && done < data.size();) {
        const std::size_t left = data.size() - done;
        const DWORD part = left > (1u << 30) ? (1u << 30) : static_cast<DWORD>(left);
        DWORD written = 0;
        ok = WriteFile(h, data.data() + done, part, &written, nullptr) != 0 && written == part;
        done += written;
    }
    ok = ok && FlushFileBuffers(h) != 0;
    ok = CloseHandle(h) != 0 && ok;
    DWORD code = ERROR_SUCCESS;
    for (int attempt = 0; ok; ++attempt) {
        if (MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) return Status::ok_status();
        // Another process that has the file open delays the replacement.
        code = GetLastError();
        ok = attempt < 200 && (code == ERROR_SHARING_VIOLATION || code == ERROR_ACCESS_DENIED);
        if (ok) Sleep(10);
    }
    DeleteFileW(tmp.c_str());
    return Status(StatusCode::IoError, code == ERROR_SUCCESS ? std::string("metadata temp write failed")
                                                             : "metadata rename failed, error=" + std::to_string(code));
#else
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (f == nullptr) return Status(StatusCode::IoError, "cannot open metadata temp file");
    bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    ok = std::fflush(f) == 0 && ok;
    ok = ::fsync(::fileno(f)) == 0 && ok;
    ok = std::fclose(f) == 0 && ok;
    std::error_code ec;
    if (ok) {
        std::filesystem::rename(tmp, path, ec);
        if (!ec) return Status::ok_status();
    }
    const std::string why = ok ? "metadata rename failed: " + ec.message() : std::string("metadata temp write failed");
    std::filesystem::remove(tmp, ec);
    return Status(StatusCode::IoError, why);
#endif
}

}  // namespace

// ---- id allocators ----
StorageBackendId StorageFabric::alloc_backend_id() { return StorageBackendId(backend_counter_++); }
StorageTierId StorageFabric::alloc_tier_id() { return StorageTierId(tier_counter_++); }
ObjectId StorageFabric::alloc_object_id() { return ObjectId(object_counter_++); }
ManifestId StorageFabric::alloc_manifest_id() { return ManifestId(manifest_counter_++); }
ReplicaId StorageFabric::alloc_replica_id() { return ReplicaId(replica_counter_++); }
PlacementId StorageFabric::alloc_placement_id() { return PlacementId(placement_counter_++); }

// ---- backend registry ----
Result<std::shared_ptr<StorageBackend>> StorageFabric::get_backend(StorageBackendId id) const {
    auto it = backends_.find(id);
    if (it == backends_.end()) return Result<std::shared_ptr<StorageBackend>>::failure(StatusCode::NotFound, "backend not registered");
    return it->second;
}

StorageBackend* StorageFabric::backend(StorageBackendId id) const {
    std::lock_guard<std::mutex> guard(mutex_);
    auto it = backends_.find(id);
    if (it == backends_.end()) return nullptr;
    return it->second.get();
}
const StorageTier* StorageFabric::tier(StorageTierId id) const {
    std::lock_guard<std::mutex> guard(mutex_);
    auto it = tiers_.find(id);
    if (it == tiers_.end()) return nullptr;
    return &it->second;
}
const BackendDescriptor* StorageFabric::backend_descriptor(StorageBackendId id) const {
    std::lock_guard<std::mutex> guard(mutex_);
    auto it = backend_descriptors_.find(id);
    if (it == backend_descriptors_.end()) return nullptr;
    return &it->second;
}

// A backend that comes back after a recovery keeps its identity: placements name
// their backend by id, and ids are handed out in registration order.
void StorageFabric::adopt_recovered_backend_locked(const std::string& name, StorageBackendId& backend, StorageTierId& tier) {
    const BackendDescriptor* match = nullptr;
    for (const auto& kv : backend_descriptors_) {
        if (backends_.count(kv.first) != 0 || kv.second.name != name) continue;
        if (match == nullptr || kv.first < match->id) match = &kv.second;
    }
    if (match != nullptr) {
        backend = match->id;
        tier = match->tier;
    } else {
        tier = alloc_tier_id();
        backend = alloc_backend_id();
    }
}

Result<StorageBackendId> StorageFabric::register_local_backend(const std::string& name,
                                                               const std::filesystem::path& root,
                                                               StorageClass storage_class) {
    std::lock_guard<std::mutex> guard(mutex_);
    StorageTierId tier_id;
    StorageBackendId backend_id;
    adopt_recovered_backend_locked(name, backend_id, tier_id);

    StorageTier t;
    t.id = tier_id;
    t.storage_class = storage_class;
    t.name = name;
    t.failure_domain = "local-multi";
    t.locality = "local";
    t.durability_class = TierDurabilityClass::LOCAL;
    t.eviction_capable = true;
    t.persistent = true;
    t.freshness = Freshness::CURRENT;
    t.health = Health::HEALTHY;
    t.concurrency = 8;

    BackendDescriptor desc;
    desc.id = backend_id;
    desc.tier = tier_id;
    desc.node = StorageNodeId(1);
    desc.name = name;
    desc.generation = BackendGeneration(1);
    desc.health = Health::HEALTHY;
    desc.freshness = Freshness::CURRENT;
    desc.provenance = (storage_class == StorageClass::LOCAL_FILESYSTEM)
        ? MeasurementKind::MEASURED : MeasurementKind::MEASURED;
    desc.capabilities = {BackendCapability::kWrite, BackendCapability::kRead,
                         BackendCapability::kDelete, BackendCapability::kEnumerate,
                         BackendCapability::kFlush, BackendCapability::kAtomicRename,
                         BackendCapability::kFreeSpaceQuery, BackendCapability::kVerify,
                         BackendCapability::kPersistent, BackendCapability::kEvictable};

    auto be = std::make_shared<LocalBackend>(desc, t, root);
    std::error_code ec;
    if (!std::filesystem::is_directory(root / "objects", ec)) {
        return Result<StorageBackendId>::failure(StatusCode::IoError, "cannot use the backend root '" + root.string() + "'");
    }
    // Blobs that are already there belong to a state that may still be
    // recovered: new blobs never take their names.
    const auto present = be->enumerate();
    if (present.failed()) return Result<StorageBackendId>::failure(present.error_code(), present.error_message());
    for (const auto& key : present.value()) blob_counter_ = std::max(blob_counter_, blob_number(key) + 1);
    tiers_[tier_id] = std::move(t);
    backends_.emplace(backend_id, be);
    backend_descriptors_[backend_id] = desc;

    BackendCapacity cap;
    {
        auto q = be->query_capacity();
        if (q.ok()) cap = q.value();
        else cap.unknown = true;
    }
    backend_descriptors_[backend_id].capacity = cap;
    capacity_probe_[backend_id] = cap;
    reservations_.register_backend(backend_id, cap);
    return backend_id;
}

Result<StorageBackendId> StorageFabric::register_synthetic_backend(const std::string& name,
                                                                   const SyntheticProfile& profile) {
#ifndef STORAGEFABRIC_HAS_SYNTHETIC_BACKENDS
    (void)name; (void)profile;
    return Result<StorageBackendId>::failure(StatusCode::Unsupported, "built without synthetic backends");
#else
    std::lock_guard<std::mutex> guard(mutex_);
    StorageTierId tier_id;
    StorageBackendId backend_id;
    adopt_recovered_backend_locked(name, backend_id, tier_id);

    StorageTier t;
    t.id = tier_id;
    t.storage_class = profile.storage_class;
    t.name = name;
    t.failure_domain = profile.failure_domain;
    t.locality = profile.locality;
    t.durability_class = profile.persistent ? TierDurabilityClass::LOCAL : TierDurabilityClass::EPHEMERAL;
    t.eviction_capable = profile.evictable;
    t.persistent = profile.persistent;
    t.freshness = profile.freshness;
    t.health = profile.health;
    t.concurrency = 4;
    t.nominal_capacity_bytes = {profile.total_bytes, MeasurementKind::SYNTHETIC, 0};
    t.measured_free_bytes = {profile.free_bytes, MeasurementKind::SYNTHETIC, 0};
    t.read_throughput_bps = {profile.read_bps, MeasurementKind::SYNTHETIC, 0};
    t.write_throughput_bps = {profile.write_bps, MeasurementKind::SYNTHETIC, 0};
    t.read_latency_s = {profile.read_latency_s, MeasurementKind::SYNTHETIC, 0};
    t.write_latency_s = {profile.write_latency_s, MeasurementKind::SYNTHETIC, 0};
    t.cost_class = profile.cost_class;

    BackendDescriptor desc;
    desc.id = backend_id;
    desc.tier = tier_id;
    desc.node = StorageNodeId(2);
    desc.name = name;
    desc.generation = profile.generation;
    desc.health = profile.health;
    desc.freshness = profile.freshness;
    desc.provenance = MeasurementKind::SYNTHETIC;
    desc.capacity.total_bytes = profile.total_bytes;
    desc.capacity.free_bytes = profile.free_bytes;
    desc.capabilities = {BackendCapability::kWrite, BackendCapability::kRead,
                         BackendCapability::kDelete, BackendCapability::kEnumerate,
                         BackendCapability::kVerify};
    if (profile.persistent) desc.capabilities.push_back(BackendCapability::kPersistent);
    if (profile.evictable) desc.capabilities.push_back(BackendCapability::kEvictable);

    auto be = std::make_shared<SyntheticBackend>(desc, t, profile);
    tiers_[tier_id] = std::move(t);
    backends_.emplace(backend_id, be);
    backend_descriptors_[backend_id] = desc;
    capacity_probe_[backend_id] = desc.capacity;
    reservations_.register_backend(backend_id, desc.capacity);
    return backend_id;
#endif
}

// ---- catalog ----
StorageFabric::CatalogEntry* StorageFabric::get_entry(ObjectId object) {
    auto it = catalog_.find(object);
    if (it == catalog_.end()) return nullptr;
    return &it->second;
}
const StorageFabric::CatalogEntry* StorageFabric::get_entry(ObjectId object) const {
    auto it = catalog_.find(object);
    if (it == catalog_.end()) return nullptr;
    return &it->second;
}

// ---- object definition ----
Result<ObjectDescriptor> StorageFabric::define_object(ObjectKind kind, std::uint64_t logical_size,
                                                      ByteSpan content, const AuthorityEnvelope& writer,
                                                      const DurabilityRequirement& durability,
                                                      RestorePriority restore_priority) {
    if (content.size() != logical_size) {
        return Result<ObjectDescriptor>::failure(StatusCode::LengthMismatch, "content size does not match logical size");
    }
    if (logical_size == 0) {
        return Result<ObjectDescriptor>::failure(StatusCode::InvalidArgument, "zero-length object");
    }
    if (static_cast<std::uint8_t>(kind) > static_cast<std::uint8_t>(ObjectKind::GENERIC_AI_STATE)) {
        return Result<ObjectDescriptor>::failure(StatusCode::InvalidArgument, "unknown object kind");
    }
    std::lock_guard<std::mutex> guard(mutex_);
    if (!writer.is_nil() && AuthorityEnvelope::compare(writer, authority_) < 0) {
        ++accounting_.stale_rejections;
        return Result<ObjectDescriptor>::failure(StatusCode::StaleAuthority,
            "stale authority (" + writer.describe() + ") cannot define an object");
    }
    ObjectDescriptor obj;
    obj.id = alloc_object_id();
    obj.generation = ObjectGeneration(1);
    obj.kind = kind;
    obj.logical_size = logical_size;
    obj.digest = ContentDigest::of(content);
    obj.owner = OwnerId(1);
    obj.provenance.origin = AuthorityOrigin::RUNNER;
    obj.provenance.worker = writer.worker;
    obj.provenance.boot = writer.boot;
    obj.provenance.authority_generation = writer.generation;
    obj.provenance.creator = "runner";
    obj.durability = durability;
    obj.restore_priority = restore_priority;
    obj.retention = RetentionPolicy::LRU_CLASS;
    obj.policy_generation = policy_generation_;
    obj.created_at_ms = 0;

    CatalogEntry entry;
    entry.object = obj;
    entry.replica_set.object = obj.id;
    entry.replica_set.current_generation = obj.generation;
    entry.replica_set.required = std::max(durability.min_replicas, 1u);
    entry.replica_set.state = ReplicaState::UNDER_REPLICATED;
    if (catalog_.count(obj.id)) return Result<ObjectDescriptor>::failure(StatusCode::DuplicateIdentity, "duplicate object id");
    catalog_.emplace(obj.id, std::move(entry));
    ++accounting_.logical_objects;
    accounting_.logical_bytes += logical_size;
    return obj;
}

// ---- planning ----
PlanRequest StorageFabric::make_plan_request(const ObjectDescriptor& obj, std::uint32_t required_replicas) const {
    PlanRequest req;
    req.object = obj.id;
    req.object_generation = obj.generation;
    req.kind = obj.kind;
    req.logical_size = obj.logical_size;
    req.required_replicas = std::max(required_replicas, std::max(obj.durability.min_replicas, 1u));
    req.restore_priority = obj.restore_priority;
    req.locality_preference = obj.locality.preferred;
    req.policy_generation = obj.policy_generation;
    std::lock_guard<std::mutex> guard(mutex_);
    std::vector<StorageBackendId> ids;
    for (const auto& kv : backends_) ids.push_back(kv.first);
    std::sort(ids.begin(), ids.end());   // the plan depends on its inputs only.
    const auto known = [](const auto& observation) {
        return observation.is_known() ? observation.value : std::numeric_limits<double>::quiet_NaN();
    };
    for (const StorageBackendId id : ids) {
        const auto& desc = backend_descriptors_.at(id);
        const StorageTier& t = tiers_.at(desc.tier);
        TierCandidate c;
        c.backend = id;
        c.tier = desc.tier;
        c.storage_class = t.storage_class;
        c.free_bytes = reservations_.free(id);   // what is not reserved or committed yet.
        c.total_bytes = capacity_probe_.at(id).total_bytes;
        c.capacity_unknown = capacity_probe_.at(id).unknown;
        c.read_latency_s = known(t.read_latency_s);
        c.write_latency_s = known(t.write_latency_s);
        c.read_bps = known(t.read_throughput_bps);
        c.write_bps = known(t.write_throughput_bps);
        c.health = backends_.at(id)->descriptor().health;   // as it is now, not at registration.
        c.eviction_capable = t.eviction_capable;
        c.persistent = t.persistent;
        c.failure_domain = t.failure_domain;
        c.cost_class = t.cost_class;
        c.locality = t.locality;
        c.current_pressure = reservations_.reserved(id) + reservations_.committed(id);
        c.provenance = desc.provenance;
        req.candidates.push_back(std::move(c));
    }
    return req;
}

StoragePlan StorageFabric::plan(const PlanRequest& req) const {
    return storagefabric::plan(req);
}

// ---- reservation ----
Result<Reservation> StorageFabric::reserve_for(const ObjectDescriptor& obj, StorageBackendId backend,
                                               const PublishOptions& opts) {
    const auto auth = opts.authority.is_nil() ? authority_ : opts.authority;
    ReservationGeneration gen(auth.generation.value());
    return reservations_.reserve(backend, obj.logical_size, gen, auth.worker, "publish " + obj.id.str());
}

// ---- transactional publish ----
// --- publish_to ---
Result<PlacementRecord> StorageFabric::publish_to(const ObjectDescriptor& obj, ByteSpan content,
                                                  StorageBackendId backend_id, const PublishOptions& opts) {
    if (content.size() != obj.logical_size) {
        return Result<PlacementRecord>::failure(StatusCode::LengthMismatch, "content size mismatch");
    }
    // Publication mutates the catalog, blob index, manifests and placements that
    // read/verify/evict/save/recover access under the same lock.
    std::lock_guard<std::mutex> lock(mutex_);
    const AuthorityEnvelope auth = opts.authority.is_nil() ? authority_ : opts.authority;
    if (auth.is_nil()) return Result<PlacementRecord>::failure(StatusCode::InvalidArgument, "no authority set");
    // Authority fencing: a mutation under a strictly OLDER authority than the live
    // one is rejected as stale; the current authority (and a newer one) is accepted.
    if (!opts.authority.is_nil() && AuthorityEnvelope::compare(auth, authority_) < 0) {
        ++accounting_.stale_rejections;
        return Result<PlacementRecord>::failure(StatusCode::StaleAuthority,
            "stale authority (epoch=" + auth.epoch.str() + " boot=" + auth.boot.str() +
            " gen=" + auth.generation.str() + ") is not authoritative over epoch=" +
            authority_.epoch.str() + " boot=" + authority_.boot.str());
    }

    auto be_res = get_backend(backend_id);
    if (be_res.failed()) return Result<PlacementRecord>::failure(be_res.error_code(), be_res.error_message());
    auto be = be_res.value();

    // reserve
    const auto res_res = reserve_for(obj, backend_id, opts);
    if (res_res.failed()) return Result<PlacementRecord>::failure(res_res.error_code(), res_res.error_message());
    auto guard = std::make_unique<ReservationGuard>(&reservations_, res_res.value());

    // The bytes must be the ones the object was defined with.
    auto* entryp = get_entry(obj.id);
    if (!entryp) return Result<PlacementRecord>::failure(StatusCode::NotFound, "object not in catalog");
    auto& entry = *entryp;
    if (entry.object.generation != obj.generation) {
        return Result<PlacementRecord>::failure(StatusCode::StaleGeneration, "object generation is not current");
    }
    if (entry.object.logical_size != obj.logical_size || !(entry.object.digest == obj.digest) ||
        !(ContentDigest::of(content) == entry.object.digest)) {
        return Result<PlacementRecord>::failure(StatusCode::DigestMismatch, "content is not the content of the object");
    }

    // Build manifest chunks (single chunk unless chunk_size set).
    Manifest man;
    man.id = alloc_manifest_id();
    man.generation = ManifestGeneration(1);
    man.object = obj.id;
    man.object_generation = obj.generation;
    man.total_logical_length = obj.logical_size;

    // Blobs another copy of this object already uses: sharing one of them would
    // count a single physical copy as two replicas.
    std::set<BlobId> other_copies;
    for (const PlacementId id : entry.placements) {
        const auto pit = placements_.find(id);
        if (pit == placements_.end() || pit->second.lifecycle == PlacementLifecycle::EVICTED) continue;
        const auto mit = manifests_.find(pit->second.manifest);
        if (mit == manifests_.end()) continue;
        for (const auto& c : mit->second.chunks) other_copies.insert(c.blob);
    }

    // Until the placement is recorded, a failure gives back every blob
    // reference taken so far and removes what was written.
    std::vector<BlobId> taken;
    const auto abandon = [&](StatusCode code, std::string why) {
        std::vector<BlobId> reclaimed;
        for (const BlobId b : taken) release_blob_locked(b, reclaimed);
        for (const BlobId b : reclaimed) (void)be->remove(blob_key(b));
        return Result<PlacementRecord>::failure(code, std::move(why));
    };

    const std::uint64_t chunk = opts.chunk_size == 0 ? obj.logical_size : opts.chunk_size;
    std::uint64_t offset = 0;
    while (offset < obj.logical_size) {
        const std::uint64_t len = std::min(chunk, obj.logical_size - offset);
        const ByteSpan slice = content.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(len));
        const ContentDigest d = ContentDigest::of(slice);
        // dedup check
        BlobId bid;
        auto it = blob_by_digest_.find(d);
        // Dedup only onto a live blob held by this same backend: a placement's
        // chunks are read from its own backend.
        bool reuse = opts.dedupe && it != blob_by_digest_.end() &&
                     blob_refs_.count(it->second) != 0 &&
                     blob_backend_.count(it->second) != 0 &&
                     blob_backend_.at(it->second) == backend_id &&
                     other_copies.count(it->second) == 0;
        // A blob that was damaged since is not shared; the content is written anew.
        if (reuse && opts.eager_verify && !holds_digest(*be, it->second, d)) reuse = false;
        if (reuse) {
            bid = it->second;
            ++blob_refs_[bid];
            taken.push_back(bid);
            accounting_.deduplicated_bytes += len;   // content-addressed dedup saved these bytes
        } else {
            bid = BlobId(blob_counter_++);
            const std::string key = blob_key(bid);
            auto put = be->put(slice, key);
            if (put.failed()) {
                ++accounting_.backend_failures;
                return abandon(put.error_code(), put.error_message());
            }
            blob_digest_[bid] = d;
            blob_sizes_[bid] = len;
            blob_refs_[bid] = 1;
            blob_by_digest_[d] = bid;
            blob_backend_[bid] = backend_id;
            ++accounting_.physical_blobs;
            accounting_.physical_bytes += len;
            taken.push_back(bid);
            // eager verify: recompute the chunk digest from the backend
            if (opts.eager_verify && !holds_digest(*be, bid, d)) {
                ++accounting_.integrity_failures;
                return abandon(StatusCode::DigestMismatch, "chunk digest mismatch after write");
            }
        }
        ChunkDescriptor c;
        c.id = ChunkId(offset + 1);
        c.generation = ChunkGeneration(1);
        c.offset = offset;
        c.logical_length = len;
        c.physical_length = len;
        c.digest = d;
        c.blob = bid;
        c.provenance = AuthorityOrigin::WORKER;
        man.chunks.push_back(std::move(c));
        offset += len;
    }
    man.sort_chunks();
    man.manifest_digest = compute_manifest_digest(man);
    const auto mval = man.validate();
    if (!mval.ok()) return abandon(mval.code(), mval.message());
    // detect duplicate manifest id
    if (manifests_.count(man.id)) return abandon(StatusCode::DuplicateIdentity, "duplicate manifest id");

    // placement record (guard: PLANNED -> RESERVED -> WRITING -> VERIFYING -> AVAILABLE)
    PlacementRecord p;
    p.id = alloc_placement_id();
    p.object = obj.id;
    p.object_generation = obj.generation;
    p.replica = alloc_replica_id();
    p.replica_generation = ReplicaGeneration(1);
    p.backend = backend_id;
    p.tier = backend_descriptors_.at(backend_id).tier;
    p.volume = VolumeId(1);
    p.key = "placements/placement-" + p.id.str();
    p.manifest = man.id;
    p.logical_size = obj.logical_size;
    p.physical_size = obj.logical_size;
    p.digest = obj.digest;
    p.durability_replicas = std::max(opts.required_replicas, std::max(obj.durability.min_replicas, 1u));
    p.locality = tiers_.at(backend_descriptors_.at(backend_id).tier).locality;
    p.lifecycle = PlacementLifecycle::AVAILABLE;
    p.freshness = Freshness::CURRENT;
    p.authority_generation = auth.generation;
    p.provenance = AuthorityOrigin::WORKER;
    p.writer_worker = auth.worker;
    p.writer_boot = auth.boot;
    p.placement_generation = PlacementGeneration(1);
    p.created_at_ms = 0;
    p.available_at_ms = 0;
    if (placements_.count(p.id)) return abandon(StatusCode::DuplicateIdentity, "duplicate placement id");

    // reserve commit
    const Status committed = guard->commit(p.id);
    if (committed.failed()) return abandon(StatusCode::NegativeAccounting, "reservation commit failed: " + committed.message());
    accounting_.committed_bytes += p.physical_size;
    manifests_.emplace(man.id, man);
    ++accounting_.manifests;
    accounting_.chunks += man.chunks.size();
    // The epoch of an accepted mutation is the live one from here on: a writer
    // of an epoch before it is stale.
    if (auth.epoch > authority_.epoch) authority_ = auth;

    // fill catalog entry
    entry.placements.push_back(p.id);
    entry.manifest = man;
    // Record every placement's replica in the replica set (so replicate() raises
    // the authoritative count and eviction of one copy after replication is legal).
    bool already = false;
    for (const auto& rp : entry.replica_set.replicas) { if (rp.id == p.replica) { already = true; break; } }
    if (!already) {
        ReplicaInfo ri;
        ri.id = p.replica;
        ri.generation = p.replica_generation;
        ri.backend = backend_id;
        ri.node = backend_descriptors_.at(backend_id).node;
        ri.failure_domain = tiers_.at(backend_descriptors_.at(backend_id).tier).failure_domain;
        ri.logical_size = p.logical_size;
        ri.physical_size = p.physical_size;
        ri.state = ReplicaState::HEALTHY;
        ri.placement_generation = p.placement_generation;
        ri.authoritative = true;
        entry.replica_set.replicas.push_back(std::move(ri));
    }
    entry.replica_set.required = std::max(entry.replica_set.required, p.durability_replicas);
    refresh_replica_counts(entry.replica_set);
    entry.replica_set.authority_generation = auth.generation;
    entry.replica_set.updated_at_ms = 0;

    placements_.emplace(p.id, p);
    ++accounting_.replicas;
    ++accounting_.active_placements;
    return p;
}

Result<PlacementRecord> StorageFabric::publish(const ObjectDescriptor& obj, ByteSpan content,
                                               const PublishOptions& opts) {
    const PlanRequest pr = make_plan_request(obj, opts.required_replicas);
    const StoragePlan sp = plan(pr);
    if (!sp.feasible || !sp.selected) {
        return Result<PlacementRecord>::failure(StatusCode::InsufficientCapacity,
            sp.notes.empty() ? "no feasible placement" : sp.notes.front());
    }
    return publish_to(obj, content, sp.selected->backend, opts);
}

// ---- read / verify ----
const PlacementRecord* StorageFabric::authoritative_locked(ObjectId object) const {
    const auto* entry = get_entry(object);
    if (!entry) return nullptr;
    const PlacementRecord* best = nullptr;
    for (const PlacementId id : entry->placements) {
        const auto it = placements_.find(id);
        if (it == placements_.end() || !it->second.is_authoritative()) continue;
        if (best == nullptr || id < best->id) best = &it->second;
    }
    return best;
}

Result<PlacementRecord> StorageFabric::find_authoritative_placement(ObjectId object) const {
    std::lock_guard<std::mutex> guard(mutex_);
    if (const PlacementRecord* p = authoritative_locked(object)) return *p;
    return Result<PlacementRecord>::failure(StatusCode::NotFound, "no authoritative placement for object");
}

// Records what reading a placement showed. Intact bytes make its observation
// current again. Damaged or missing bytes end the placement: it no longer
// serves reads, counts toward durability or is shared by later publications.
void StorageFabric::note_read_locked(PlacementId placement, StatusCode outcome) const {
    const auto it = placements_.find(placement);
    if (it == placements_.end() || !it->second.is_active()) return;
    PlacementRecord& p = it->second;
    if (outcome == StatusCode::Ok) { p.freshness = Freshness::CURRENT; return; }
    if (outcome != StatusCode::DigestMismatch && outcome != StatusCode::NotFound) return; // may pass.
    p.lifecycle = PlacementLifecycle::INVALIDATED;
    p.freshness = Freshness::STALE;
    if (accounting_.active_placements > 0) --accounting_.active_placements;
    const auto ce = catalog_.find(p.object);
    if (ce != catalog_.end()) withdraw_replica(ce->second.replica_set, p.replica, ReplicaState::FAILED);
    const auto mit = manifests_.find(p.manifest);
    if (mit == manifests_.end()) return;
    for (const auto& c : mit->second.chunks) {
        const auto dit = blob_by_digest_.find(c.digest);
        if (dit != blob_by_digest_.end() && dit->second == c.blob) blob_by_digest_.erase(dit);
    }
}

Result<Bytes> StorageFabric::read(ObjectId object, std::optional<PlacementId> placement) const {
    // Without a named placement every authoritative copy is a source, in order
    // of its id, until one of them holds the object's bytes.
    std::set<PlacementId> tried;
    Status failure(StatusCode::NotFound, "no authoritative placement for object");
    for (;;) {
        PlacementRecord p;
        Manifest man;
        std::shared_ptr<StorageBackend> be;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            const PlacementRecord* source = nullptr;
            if (placement) {
                if (!tried.empty()) return failure;
                const auto it = placements_.find(*placement);
                if (it == placements_.end()) return Result<Bytes>::failure(StatusCode::NotFound, "placement not found");
                if (it->second.object != object) return Result<Bytes>::failure(StatusCode::NotFound, "placement does not belong to the object");
                if (!it->second.is_active()) {
                    return Result<Bytes>::failure(StatusCode::InvalidState,
                        std::string("placement cannot be read: ") + to_string(it->second.lifecycle));
                }
                source = &it->second;
            } else if (const auto* entry = get_entry(object)) {
                for (const PlacementId id : entry->placements) {
                    const auto it = placements_.find(id);
                    if (it == placements_.end() || !it->second.is_authoritative() || tried.count(id) != 0) continue;
                    if (source == nullptr || id < source->id) source = &it->second;
                }
            }
            if (source == nullptr) return failure;
            tried.insert(source->id);
            const auto mit = manifests_.find(source->manifest);
            if (mit == manifests_.end()) { failure = Status(StatusCode::NotFound, "manifest not found"); continue; }
            const auto bit = backends_.find(source->backend);
            if (bit == backends_.end()) { failure = Status(StatusCode::BackendUnavailable, "backend not registered"); continue; }
            p = *source;
            man = mit->second;
            be = bit->second;
            ++accounting_.active_reads;
        }
        auto data = load_chunks(*be, man);
        StatusCode outcome = data.ok() ? StatusCode::Ok : data.error_code();
        if (data.ok() && !(ContentDigest::of(ByteSpan(data.value().data(), data.value().size())) == p.digest)) {
            outcome = StatusCode::DigestMismatch;
        }
        std::lock_guard<std::mutex> guard(mutex_);
        --accounting_.active_reads;
        if (outcome == StatusCode::DigestMismatch) ++accounting_.integrity_failures;
        note_read_locked(p.id, outcome);
        if (outcome == StatusCode::Ok) return data;
        failure = data.ok() ? Status(outcome, "stored bytes do not match the object's digest") : data.status();
    }
}

Result<VerifyResult> StorageFabric::verify(PlacementId placement) const {
    PlacementRecord p;
    Manifest man;
    std::shared_ptr<StorageBackend> be;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        auto pit = placements_.find(placement);
        if (pit == placements_.end()) return Result<VerifyResult>::failure(StatusCode::NotFound, "placement not found");
        p = pit->second;
        if (p.lifecycle == PlacementLifecycle::EVICTED) return Result<VerifyResult>::failure(StatusCode::InvalidState, "placement was evicted");
        auto mit = manifests_.find(p.manifest);
        if (mit == manifests_.end()) return Result<VerifyResult>::failure(StatusCode::NotFound, "manifest not found");
        man = mit->second;
        auto be_res = get_backend(p.backend);
        if (be_res.failed()) return Result<VerifyResult>::failure(be_res.error_code(), be_res.error_message());
        be = be_res.value();
    }
    const auto data = load_chunks(*be, man);
    VerifyResult v;
    if (data.ok()) {
        v.size = data.value().size();
        v.digest = ContentDigest::of(ByteSpan(data.value().data(), data.value().size()));
        v.ok = v.digest == p.digest;
        v.code = v.ok ? StatusCode::Ok : StatusCode::DigestMismatch;
    }
    std::lock_guard<std::mutex> guard(mutex_);
    if (data.failed()) {
        if (data.error_code() == StatusCode::NotFound) ++accounting_.integrity_failures;
        note_read_locked(placement, data.error_code());
        return Result<VerifyResult>::failure(data.error_code(), data.error_message());
    }
    if (!v.ok) ++accounting_.integrity_failures;
    note_read_locked(placement, v.code);
    return v;
}

// ---- replication / movement ----
Result<PlacementRecord> StorageFabric::replicate(const PlacementRecord& source, StorageBackendId target,
                                                 const PublishOptions& opts) {
    ObjectDescriptor obj;
    std::uint32_t required = 0;
    {
        // The runtime's own record decides, not the caller's copy of it.
        std::lock_guard<std::mutex> guard(mutex_);
        auto* ep = get_entry(source.object);
        if (!ep) return Result<PlacementRecord>::failure(StatusCode::NotFound, "object not in catalog");
        const auto it = placements_.find(source.id);
        if (it == placements_.end() || it->second.object != source.object) {
            return Result<PlacementRecord>::failure(StatusCode::NotFound, "source placement not found");
        }
        if (!it->second.is_authoritative()) {
            return Result<PlacementRecord>::failure(StatusCode::InvalidState,
                std::string("source placement is not authoritative: ") + to_string(it->second.lifecycle));
        }
        obj = ep->object;
        required = it->second.durability_replicas;
    }
    auto data = read(source.object, source.id);
    if (data.failed()) return Result<PlacementRecord>::failure(data.error_code(), data.error_message());
    PublishOptions o = opts;
    if (o.required_replicas == 0) o.required_replicas = required;
    auto copy = publish_to(obj, data.value(), target, o);
    if (copy.ok()) {
        std::lock_guard<std::mutex> guard(mutex_);
        accounting_.transferred_bytes += copy.value().physical_size;
    }
    return copy;
}

Result<PlacementRecord> StorageFabric::move(const PlacementRecord& source, StorageBackendId target,
                                            const PublishOptions& opts) {
    auto rep = replicate(source, target, opts);
    if (rep.failed()) return rep;
    // demote the source placement to STALE (movement, not eviction), unless it
    // was evicted or withdrawn in the meantime
    std::lock_guard<std::mutex> guard(mutex_);
    auto it = placements_.find(source.id);
    if (it != placements_.end() && it->second.is_active()) {
        it->second.lifecycle = PlacementLifecycle::STALE;
        if (accounting_.active_placements > 0) --accounting_.active_placements;
        // ...and its replica, so it no longer counts toward durability.
        if (auto* ep = get_entry(it->second.object)) withdraw_replica(ep->replica_set, it->second.replica, ReplicaState::STALE);
    }
    return rep;
}

// ---- eviction ----
EvictionDecision StorageFabric::eviction_decision_locked(PlacementId placement) const {
    auto it = placements_.find(placement);
    if (it == placements_.end()) return {false, "placement not found", StatusCode::NotFound};
    const PlacementRecord& p = it->second;
    if (p.lifecycle == PlacementLifecycle::EVICTED) return {false, "placement already evicted", StatusCode::InvalidState};
    const auto* ep = get_entry(p.object);
    if (!ep) return {false, "object not found", StatusCode::NotFound};
    const ReplicaSet& rs = ep->replica_set;
    // would removing this authoritative copy drop below required?
    if (rs.authoritative_replicas <= rs.required && p.lifecycle == PlacementLifecycle::AVAILABLE) {
        return {false, "eviction rejected because removing ReplicaId " + p.replica.str() +
                       " would reduce authoritative replicas below required durability (" +
                       std::to_string(rs.required) + ")", StatusCode::EvictionUnsafe};
    }
    return {true, "eviction allowed", StatusCode::Ok};
}

EvictionDecision StorageFabric::can_evict(PlacementId placement) const {
    std::lock_guard<std::mutex> guard(mutex_);
    return eviction_decision_locked(placement);
}

// Gives back one reference to a blob. The last one drops it from the dedup
// index, so nothing dedups onto it, and lists it for removal from its backend.
void StorageFabric::release_blob_locked(BlobId blob, std::vector<BlobId>& reclaimed) {
    const auto rit = blob_refs_.find(blob);
    if (rit == blob_refs_.end()) return;
    const std::uint64_t size = blob_sizes_[blob];
    if (rit->second > 1) {
        --rit->second;
        accounting_.deduplicated_bytes -= std::min(accounting_.deduplicated_bytes, size);
        return;
    }
    reclaimed.push_back(blob);
    blob_refs_.erase(rit);
    const auto dit = blob_digest_.find(blob);
    if (dit != blob_digest_.end()) {
        const auto iit = blob_by_digest_.find(dit->second);
        if (iit != blob_by_digest_.end() && iit->second == blob) blob_by_digest_.erase(iit);
        blob_digest_.erase(dit);
    }
    blob_sizes_.erase(blob);
    blob_backend_.erase(blob);
    if (accounting_.physical_blobs > 0) --accounting_.physical_blobs;
    accounting_.physical_bytes -= std::min(accounting_.physical_bytes, size);
}

Result<EvictionDecision> StorageFabric::evict(PlacementId placement) {
    EvictionDecision decision;
    std::vector<BlobId> reclaimed;
    std::shared_ptr<StorageBackend> be;
    {
        // The checks and the state change happen under one lock: two evictions
        // must not both pass the durability check (or both release the blobs).
        std::lock_guard<std::mutex> guard(mutex_);
        decision = eviction_decision_locked(placement);
        if (!decision.allowed) return decision;
        decision.reason = "eviction completed";
        PlacementRecord& p = placements_.at(placement);
        if (p.is_active() && accounting_.active_placements > 0) --accounting_.active_placements;
        p.lifecycle = PlacementLifecycle::EVICTED;
        p.freshness = Freshness::STALE;
        const auto mit = manifests_.find(p.manifest);
        if (mit != manifests_.end()) { for (const auto& c : mit->second.chunks) release_blob_locked(c.blob, reclaimed); }
        accounting_.evicted_bytes += p.physical_size;
        accounting_.committed_bytes -= std::min(accounting_.committed_bytes, p.physical_size);
        // Drop the replica from the replica set so authoritative count is accurate.
        if (auto* ep = get_entry(p.object)) {
            auto& reps = ep->replica_set.replicas;
            for (auto rp = reps.begin(); rp != reps.end(); ++rp) {
                if (rp->id == p.replica) {
                    reps.erase(rp);
                    if (accounting_.replicas > 0) --accounting_.replicas;
                    break;
                }
            }
            refresh_replica_counts(ep->replica_set);
        }
        reservations_.remove_committed(p.backend, p.physical_size);
        const auto bit = backends_.find(p.backend);
        if (bit != backends_.end()) be = bit->second;
    }
    // Backend IO outside the global lock.
    std::size_t left = be ? 0 : reclaimed.size();
    if (be) {
        for (const auto& b : reclaimed) {
            if (be->remove(blob_key(b)).failed()) ++left;
        }
    }
    if (left != 0) {
        // The placement is gone, but its bytes still occupy the backend.
        decision.reason += "; " + std::to_string(left) + " blob(s) could not be removed from the backend";
        std::lock_guard<std::mutex> guard(mutex_);
        ++accounting_.backend_failures;
    }
    return decision;
}

// ---- persistence ----
Status StorageFabric::save(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> guard(mutex_);
    MetadataSnapshot snap;
    snap.epoch = authority_.epoch;
    snap.authority = authority_;
    snap.policy_generation = policy_generation_;
    snap.saved_at_ms = 0;
    snap.accounting = accounting_;
    snap.accounting.active_reads = 0;   // no read outlives this process.
    for (const auto& kv : catalog_) {
        snap.objects.push_back(kv.second.object);
        snap.replica_sets.push_back(kv.second.replica_set);
    }
    for (const auto& kv : manifests_) snap.manifests.push_back(kv.second);
    for (const auto& kv : placements_) snap.placements.push_back(kv.second);
    for (const auto& kv : backend_descriptors_) snap.backends.push_back(kv.second);
    // The same state always has the same encoding and digest.
    const auto by_id = [](const auto& a, const auto& b) { return a.id < b.id; };
    std::sort(snap.objects.begin(), snap.objects.end(), by_id);
    std::sort(snap.manifests.begin(), snap.manifests.end(), by_id);
    std::sort(snap.placements.begin(), snap.placements.end(), by_id);
    std::sort(snap.backends.begin(), snap.backends.end(), by_id);
    std::sort(snap.replica_sets.begin(), snap.replica_sets.end(),
              [](const ReplicaSet& a, const ReplicaSet& b) { return a.object < b.object; });

    Bytes blob;
    const PersistResult pr = serialize_snapshot(snap, blob);
    if (!pr.ok) return Status(pr.code, "serialize failed: " + pr.detail);
    // A state that could not be read back must not replace one that can.
    MetadataSnapshot check;
    const PersistResult back = deserialize_snapshot(ByteSpan(blob.data(), blob.size()), check);
    if (!back.ok) return Status(back.code, "state cannot be saved: " + back.detail);

    const Status written = replace_file(path, blob);
    if (written.failed()) return written;
    last_save_path_ = path;
    return Status::ok_status();
}

Status StorageFabric::recover(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return Status(StatusCode::NotFound, "metadata file not found");
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (bytes.empty()) return Status(StatusCode::Truncated, "empty metadata file");
    MetadataSnapshot snap;
    const PersistResult pr = deserialize_snapshot(ByteSpan(bytes.data(), bytes.size()), snap);
    if (!pr.ok) return Status(pr.code, "deserialize failed: " + pr.detail);

    std::lock_guard<std::mutex> guard(mutex_);
    if (!catalog_.empty() || !placements_.empty()) {
        return Status(StatusCode::InvalidState, "recover needs a runtime that holds no objects");
    }

    // The parts of the state must fit together before any of it is taken over.
    std::unordered_map<ObjectId, const ObjectDescriptor*> objects;
    std::unordered_map<ManifestId, const Manifest*> manifests;
    std::set<StorageBackendId> saved_backends;
    for (const auto& o : snap.objects) objects.emplace(o.id, &o);
    for (const auto& m : snap.manifests) manifests.emplace(m.id, &m);
    for (const auto& b : snap.backends) saved_backends.insert(b.id);
    for (const auto& p : snap.placements) {
        const auto oit = objects.find(p.object);
        const auto mit = manifests.find(p.manifest);
        if (oit == objects.end() || mit == manifests.end() || saved_backends.count(p.backend) == 0) {
            return Status(StatusCode::Malformed, "placement " + p.id.str() + " names an object, manifest or backend that is not in the state");
        }
        const Manifest& m = *mit->second;
        if (m.object != p.object || m.total_logical_length != p.logical_size || !(p.digest == oit->second->digest)) {
            return Status(StatusCode::Malformed, "placement " + p.id.str() + " does not match its object and manifest");
        }
        if (!m.validate().ok() || !(compute_manifest_digest(m) == m.manifest_digest)) {
            return Status(StatusCode::IntegrityMismatch, "manifest " + m.id.str() + " is damaged");
        }
    }
    for (const auto& rs : snap.replica_sets) {
        if (objects.count(rs.object) == 0) return Status(StatusCode::Malformed, "replica set of an object that is not in the state");
    }

    // Backends are numbered in registration order, which may differ from the
    // saved one. A saved backend is the registered one of the same name; one
    // that is not registered keeps an id no registered backend has.
    for (const auto& b : snap.backends) {
        backend_counter_ = std::max(backend_counter_, b.id.value() + 1);
        tier_counter_ = std::max(tier_counter_, b.tier.value() + 1);
    }
    std::unordered_map<StorageBackendId, StorageBackendId> backend_now;
    std::set<StorageBackendId> matched;
    const auto registered_as = [&](StorageBackendId id, const std::string& name) {
        return backends_.count(id) != 0 && matched.count(id) == 0 && backend_descriptors_.at(id).name == name;
    };
    for (const auto& b : snap.backends) {
        if (registered_as(b.id, b.name)) { backend_now[b.id] = b.id; matched.insert(b.id); }
    }
    std::vector<StorageBackendId> registered;
    for (const auto& kv : backends_) registered.push_back(kv.first);
    std::sort(registered.begin(), registered.end());
    for (const auto& b : snap.backends) {
        if (backend_now.count(b.id) != 0) continue;
        for (const StorageBackendId id : registered) {
            if (registered_as(id, b.name)) { backend_now[b.id] = id; matched.insert(id); break; }
        }
        if (backend_now.count(b.id) != 0) continue;
        BackendDescriptor absent = b;
        if (backends_.count(b.id) != 0) { absent.id = alloc_backend_id(); absent.tier = alloc_tier_id(); }
        backend_now[b.id] = absent.id;
        backend_descriptors_[absent.id] = absent;
    }

    // Repopulate catalog from snapshot.
    for (const auto& o : snap.objects) {
        CatalogEntry entry;
        entry.object = o;
        entry.replica_set.object = o.id;
        entry.replica_set.current_generation = o.generation;
        entry.replica_set.required = std::max(o.durability.min_replicas, 1u);
        catalog_.emplace(o.id, std::move(entry));
    }
    for (const auto& rs : snap.replica_sets) {
        ReplicaSet& now = catalog_.at(rs.object).replica_set;
        now = rs;
        for (auto& rp : now.replicas) {
            const auto it = backend_now.find(rp.backend);
            if (it != backend_now.end()) rp.backend = it->second;
        }
        refresh_replica_counts(now);
    }
    for (const auto& m : snap.manifests) manifests_.emplace(m.id, m);
    for (const auto& saved : snap.placements) {
        PlacementRecord p = saved;
        p.backend = backend_now.at(p.backend);
        p.tier = backend_descriptors_.at(p.backend).tier;
        // Nobody has looked at the stored bytes since the restart.
        if (p.is_active()) p.freshness = Freshness::REVALIDATION_REQUIRED;
        catalog_.at(p.object).placements.push_back(p.id);
        placements_.emplace(p.id, std::move(p));
    }
    policy_generation_ = snap.policy_generation;
    accounting_ = snap.accounting;

    // Rebuild blob refcounts and the dedup index from the chunks of the placements
    // that still hold them (an evicted placement's blobs may be gone); each blob
    // lives on its placement's backend.
    for (const auto& saved : snap.placements) {
        const PlacementRecord& pl = placements_.at(saved.id);
        if (pl.lifecycle == PlacementLifecycle::EVICTED) continue;
        for (const auto& c : manifests_.at(pl.manifest).chunks) {
            blob_digest_[c.blob] = c.digest;
            blob_sizes_[c.blob] = c.physical_length;
            if (pl.is_active()) blob_by_digest_[c.digest] = c.blob;
            blob_backend_[c.blob] = pl.backend;
            ++blob_refs_[c.blob];
        }
    }
    recount_locked();
    // Ids issued after recovery must not collide with recovered ones.
    for (const auto& m : manifests_) {
        if (m.first.value() >= manifest_counter_) manifest_counter_ = m.first.value() + 1;
        for (const auto& c : m.second.chunks) {
            if (c.blob.value() >= blob_counter_) blob_counter_ = c.blob.value() + 1;
        }
    }
    for (const auto& o : snap.objects) {
        if (o.id.value() >= object_counter_) object_counter_ = o.id.value() + 1;
    }
    for (const auto& pl : snap.placements) {
        if (pl.id.value() >= placement_counter_) placement_counter_ = pl.id.value() + 1;
        if (pl.replica.value() >= replica_counter_) replica_counter_ = pl.replica.value() + 1;
    }
    for (const auto& rs : snap.replica_sets) {
        for (const auto& rp : rs.replicas) {
            if (rp.id.value() >= replica_counter_) replica_counter_ = rp.id.value() + 1;
        }
    }

    // Live process authority is cleared: start a fresh epoch/authority.
    const CoordinatorEpoch fresh_epoch = std::max({snap.epoch, snap.authority.epoch, authority_.epoch}).next();
    AuthorityEnvelope fresh;
    fresh.epoch = fresh_epoch;
    fresh.boot = WorkerBootId(worker_boot_nonce());
    fresh.worker = WorkerId(0);
    fresh.generation = AuthorityGeneration(1);
    fresh.origin = AuthorityOrigin::RECOVERY;
    authority_ = fresh;
    recovered_ = true;
    recovery_note_ = "Recovered metadata; live worker authority cleared; backend observations require revalidation";
    ++accounting_.participant_restarts;

    // Backend observations downgraded to REVALIDATION_REQUIRED.
    for (auto& bd : backend_descriptors_) bd.second.freshness = Freshness::REVALIDATION_REQUIRED;
    last_save_path_ = path;
    return Status::ok_status();
}

// ---- explanation API ----
std::string StorageFabric::explain_placement(ObjectId object) const {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto* ep = get_entry(object);
    if (!ep) return "No placement known for object.";
    const PlacementRecord* p = authoritative_locked(object);
    if (!p) return "Object defined but no authoritative placement.";
    const auto bit = backend_descriptors_.find(p->backend);
    const auto tit = tiers_.find(p->tier);
    const ReplicaSet& rs = ep->replica_set;
    std::string s = "Placement " + p->id.str() + " for object " + object.str() + " on backend " + p->backend.str();
    s += " (" + (bit != backend_descriptors_.end() ? bit->second.name : std::string("unknown"));
    s += ", class " + std::string(tit != tiers_.end() ? to_string(tit->second.storage_class) : "UNKNOWN") + ")";
    s += " is authoritative: lifecycle=" + std::string(to_string(p->lifecycle)) + " freshness=" + to_string(p->freshness);
    s += "; replica set required=" + std::to_string(rs.required) + " authoritative=" +
         std::to_string(rs.authoritative_replicas) + " state=" + to_string(rs.state) + ".";
    return s;
}
std::string StorageFabric::explain_read_source(PlacementId placement) const {
    std::lock_guard<std::mutex> guard(mutex_);
    auto it = placements_.find(placement);
    if (it == placements_.end()) return "Unknown placement.";
    const auto& p = it->second;
    if (!p.is_authoritative()) {
        return "Placement " + p.id.str() + " is not a read source: lifecycle=" + std::string(to_string(p.lifecycle)) + ".";
    }
    return "Reading " + p.id.str() + " from backend " + p.backend.str() +
           " because it is an authoritative AVAILABLE replica; its digest is checked on every read.";
}
std::string StorageFabric::explain_replication(ObjectId object) const {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto* ep = get_entry(object);
    if (!ep) return "Unknown object.";
    const auto& rs = ep->replica_set;
    return "Replica set for " + object.str() + ": required=" + std::to_string(rs.required) +
           " actual=" + std::to_string(rs.actual) +
           " authoritative=" + std::to_string(rs.authoritative_replicas) + " state=" +
           std::string(to_string(rs.state)) + ".";
}
std::string StorageFabric::explain_eviction(PlacementId placement) const {
    const EvictionDecision d = can_evict(placement);
    if (d.allowed) return "Eviction allowed: " + d.reason;
    return "Eviction rejected: " + d.reason;
}
std::string StorageFabric::explain_restore(ObjectId object) const {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto* ep = get_entry(object);
    if (!ep) return "Unknown object.";
    const auto& o = ep->object;
    return "Restore of " + object.str() + " (kind " + std::string(to_string(o.kind)) +
           ", priority " + std::string(to_string(o.restore_priority)) +
           (authoritative_locked(object) ? ") will read from the authoritative replica first."
                                         : ") is not possible: no authoritative replica.");
}
std::string StorageFabric::explain_failure(ObjectId object) const {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto* ep = get_entry(object);
    if (!ep) return "Unknown object.";
    const auto& entry = *ep;
    std::string s = "Failure state for " + object.str() + ": ";
    if (entry.replica_set.authoritative_replicas == 0) s += "no authoritative replica; durability NOT satisfied.";
    else if (!entry.replica_set.meets_durability()) s += "under-replicated; durability not satisfied.";
    else s += "durability satisfied.";
    return s;
}
std::string StorageFabric::explain_recovery() const {
    std::lock_guard<std::mutex> guard(mutex_);
    if (!recovered_) return "No recovery has occurred this process lifetime.";
    return recovery_note_;
}
std::string StorageFabric::explain_backend(StorageBackendId backend) const {
    std::lock_guard<std::mutex> guard(mutex_);
    auto it = backend_descriptors_.find(backend);
    if (it == backend_descriptors_.end()) return "Unknown backend.";
    const auto& d = it->second;
    const auto live = backends_.find(backend);
    const Health health = live != backends_.end() ? live->second->descriptor().health : Health::UNKNOWN;
    return "Backend " + d.name + " (" + d.id.str() + "): health=" + std::string(to_string(health)) +
           " freshness=" + std::string(to_string(d.freshness)) +
           " provenance=" + std::string(to_string(d.provenance)) + ".";
}

// ---- accessors ----
AccountingTotals StorageFabric::accounting() const {
    std::lock_guard<std::mutex> guard(mutex_);
    AccountingTotals a = accounting_;
    a.reserved_bytes = reservations_.total_reserved();
    return a;
}

// Sets every total that describes the present state from that state.
void StorageFabric::recount_locked() {
    AccountingTotals& a = accounting_;
    a.logical_objects = catalog_.size();
    a.logical_bytes = a.replicas = 0;
    for (const auto& kv : catalog_) {
        a.logical_bytes += kv.second.object.logical_size;
        a.replicas += kv.second.replica_set.replicas.size();
    }
    a.manifests = manifests_.size();
    a.chunks = 0;
    for (const auto& kv : manifests_) a.chunks += kv.second.chunks.size();
    a.active_placements = a.committed_bytes = 0;
    for (const auto& kv : placements_) {
        if (kv.second.is_active()) ++a.active_placements;
        if (kv.second.lifecycle != PlacementLifecycle::EVICTED) a.committed_bytes += kv.second.physical_size;
    }
    a.physical_blobs = blob_refs_.size();
    a.physical_bytes = a.deduplicated_bytes = 0;
    for (const auto& kv : blob_refs_) {
        const std::uint64_t size = blob_sizes_[kv.first];
        a.physical_bytes += size;
        a.deduplicated_bytes += (kv.second - 1) * size;
    }
    a.reserved_bytes = a.active_reads = a.active_writes = 0;
}

std::vector<ObjectDescriptor> StorageFabric::objects() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::vector<ObjectDescriptor> out;
    for (const auto& kv : catalog_) out.push_back(kv.second.object);
    return out;
}
std::vector<PlacementRecord> StorageFabric::placements() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::vector<PlacementRecord> out;
    for (const auto& kv : placements_) out.push_back(kv.second);
    return out;
}
std::vector<ReplicaSet> StorageFabric::replica_sets() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::vector<ReplicaSet> out;
    for (const auto& kv : catalog_) out.push_back(kv.second.replica_set);
    return out;
}

}  // namespace storagefabric
