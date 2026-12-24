#include "storagefabric/core/runtime.h"
#include "storagefabric/core/persist.h"
#include "storagefabric/storage/local_backend.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

using namespace storagefabric;

int main() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "sfb-ex12";
    const std::filesystem::path meta = root / "metadata.sfb";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    AuthorityEnvelope auth;
    auth.epoch = CoordinatorEpoch(1);
    auth.boot = WorkerBootId(111);
    auth.worker = WorkerId(31);
    auth.generation = AuthorityGeneration(1);
    auth.origin = AuthorityOrigin::RUNNER;

    StorageFabric sf;
    sf.set_authority(auth);
    auto bid = sf.register_local_backend("persist-local", root, StorageClass::LOCAL_FILESYSTEM);
    if (bid.failed()) { std::printf("register failed: %s\n", bid.error_message().c_str()); return 1; }
    const StorageBackendId backend = bid.value();

    std::vector<std::uint8_t> content(64 * 1024);
    for (size_t i = 0; i < content.size(); ++i) content[i] = static_cast<std::uint8_t>((i * 41 + 13) & 0xFF);
    DurabilityRequirement dur;
    dur.min_replicas = 1;
    auto obj_res = sf.define_object(ObjectKind::CHECKPOINT, content.size(),
                                    ByteSpan(content.data(), content.size()), auth, dur);
    if (obj_res.failed()) { std::printf("define failed\n"); return 1; }
    const ObjectDescriptor obj = obj_res.value();
    PublishOptions opts;
    opts.authority = auth;
    opts.required_replicas = 1;
    auto pl = sf.publish(obj, ByteSpan(content.data(), content.size()), opts);
    if (pl.failed()) { std::printf("publish failed: %s\n", pl.error_message().c_str()); return 1; }

    // 1) Physical data durability: the blob files are real files on the local backend.
    auto en = sf.backend(backend)->enumerate();
    std::size_t blob_files = 0;
    if (en.ok()) for (const auto& k : en.value()) if (k.rfind("blobs/", 0) == 0) ++blob_files;
    std::printf("== Physical data durability (survives process restart) ==\n");
    std::printf("  object=%s digest=%s placed on backend=%s\n",
                obj.id.str().c_str(), obj.digest.short_hex(14).c_str(), pl.value().backend.str().c_str());
    std::printf("  blob files written to '%s/objects/blobs': %zu\n", root.string().c_str(), blob_files);

    // 2) Metadata persistence via the library save()/recover() path.
    std::printf("\n== Metadata persistence (versioned, CRC + semantic digest) ==\n");
    const Status save = sf.save(meta);
    std::printf("  save(%s): ok=%s\n", meta.string().c_str(), save.ok() ? "yes" : "no");

    // 3) Persistence primitive round-trip on a minimal snapshot.
    MetadataSnapshot snap;
    snap.epoch = auth.epoch;
    snap.authority = auth;
    snap.policy_generation = obj.policy_generation;
    snap.objects.push_back(obj);
    Bytes blob;
    const PersistResult pr = serialize_snapshot(snap, blob);
    MetadataSnapshot out;
    const PersistResult pr2 = deserialize_snapshot(ByteSpan(blob.data(), blob.size()), out);
    std::printf("\n== Persistence primitive round-trip ==\n");
    std::printf("  serialize_snapshot: ok=%s bytes=%zu crc=%08X digest=%s\n",
                pr.ok ? "yes" : "no", pr.bytes, pr.crc, pr.semantic_digest.short_hex(12).c_str());
    std::printf("  deserialize_snapshot: ok=%s code=%s detail=%s\n",
                pr2.ok ? "yes" : "no", status_name(pr2.code), pr2.detail.c_str());

    // 4) Recovery in a fresh process incarnation: the backend is matched by name.
    StorageFabric sf2;
    auto bid2 = sf2.register_local_backend("persist-local", root, StorageClass::LOCAL_FILESYSTEM);
    const Status rc = sf2.recover(meta);
    std::printf("\n== Recovery in a fresh process incarnation ==\n");
    std::printf("  recover: ok=%s code=%s\n", rc.ok() ? "yes" : "no", status_name(rc.code()));
    std::printf("  %s\n", sf2.explain_recovery().c_str());
    std::printf("  authority: %s\n", sf2.authority().describe().c_str());

    // 5) The recovered runtime serves the object, and checks its digest.
    const auto back = sf2.read(obj.id);
    const bool match = back.ok() && back.value() == content;
    std::printf("\n== Reading through the recovered runtime ==\n");
    std::printf("  read after recovery: match=%s\n", match ? "yes" : "no");
    if (!save.ok() || !pr.ok || !pr2.ok || bid2.failed() || rc.failed() || !match) { std::printf("EX12_FAILED\n"); return 1; }

    std::filesystem::remove_all(root, ec);
    std::printf("EX12_OK\n");
    return 0;
}
