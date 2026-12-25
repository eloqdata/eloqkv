#include "rocksdb_handler.h"

#include <rocksdb/db.h>
#include <unistd.h>

#include <atomic>
#include <catch2/catch_all.hpp>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "eloqkv_key.h"

/**
 * @file
 * @brief What the embedded RocksDB handler stores for a flushed key, during
 * recovery and otherwise, and when a compaction drops it. Uses a real RocksDB
 * with the handler's compaction filter.
 */

namespace
{
using txservice::FlushRecord;
using txservice::RecordStatus;

constexpr uint64_t kNoTtl = UINT64_MAX;

/** Gives the test access to the handler's encoding of a flush. */
struct Handler : public EloqKV::RocksDBHandlerImpl
{
    using EloqKV::RocksDBHandler::AddFlushRecord;
};

/** What a read of a key returns, as RocksDBHandler::FetchRecord() sees it. */
struct Stored
{
    bool found_{false};
    bool deleted_{false};
    int64_t version_{0};
    std::string object_;
};

class Store
{
public:
    Store()
        : dir_(std::filesystem::temp_directory_path() /
               ("rocksdb-handler-test-" + std::to_string(::getpid())))
    {
        std::filesystem::remove_all(dir_);
        rocksdb::Options options;
        options.create_if_missing = true;
        options.compaction_filter = &filter_;
        rocksdb::DB *db = nullptr;
        REQUIRE(rocksdb::DB::Open(options, dir_.string(), &db).ok());
        db_.reset(db);
    }

    ~Store()
    {
        db_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /** Flushes one key. */
    void Flush(const std::string &key,
               RecordStatus status,
               uint64_t commit_ts,
               uint64_t ttl,
               bool during_recovery)
    {
        std::shared_ptr<txservice::TxRecord> payload;
        if (status == RecordStatus::Normal)
        {
            auto record = std::make_shared<txservice::BlobTxRecord>();
            record->value_ = Object(ttl);
            record->ttl_ = ttl;
            payload = std::move(record);
        }
        FlushRecord flush_rec(MakeKey(key),
                              std::move(payload),
                              status,
                              commit_ts,
                              /*cce=*/nullptr,
                              /*post_flush_size=*/0,
                              /*partition_id=*/0);
        rocksdb::WriteBatch batch;
        REQUIRE(Handler::AddFlushRecord(db_->DefaultColumnFamily(),
                                        flush_rec,
                                        during_recovery,
                                        batch) > 0);
        REQUIRE(batch.Count() == 1);
        REQUIRE(db_->Write(rocksdb::WriteOptions(), &batch).ok());
    }

    Stored Read(const std::string &key)
    {
        std::string kv_key;
        EloqKV::RocksDBHandler::EncodeToKvKey(MakeKey(key), kv_key);
        std::string value;
        Stored stored;
        rocksdb::Status status =
            db_->Get(rocksdb::ReadOptions(), kv_key, &value);
        stored.found_ = status.ok();
        if (stored.found_)
        {
            EloqKV::RocksDBHandler::DeserializeRecord(value.data(),
                                                      value.size(),
                                                      stored.object_,
                                                      stored.deleted_,
                                                      stored.version_);
        }
        return stored;
    }

    /** Compacts everything at a time of the expiry clock, in ms. */
    void Compact(uint64_t expiry_clock)
    {
        expiry_clock_ = expiry_clock;
        rocksdb::CompactRangeOptions options;
        options.bottommost_level_compaction =
            rocksdb::BottommostLevelCompaction::kForce;
        REQUIRE(db_->CompactRange(options, nullptr, nullptr).ok());
    }

    /** An encoded object: its type, its TTL if it has one, and some bytes. */
    static std::string Object(uint64_t ttl)
    {
        const bool has_ttl = ttl != kNoTtl;
        std::string object(
            1,
            static_cast<char>(has_ttl ? EloqKV::RedisObjectType::TTLString
                                      : EloqKV::RedisObjectType::String));
        if (has_ttl)
        {
            object.append(reinterpret_cast<const char *>(&ttl), sizeof(ttl));
        }
        return object + "0123456789abcdef";
    }

private:
    static txservice::TxKey MakeKey(const std::string &key)
    {
        return txservice::TxKey(
            std::make_unique<EloqKV::EloqKey>(key.data(), key.size()));
    }

    std::atomic<uint64_t> expiry_clock_{0};
    EloqKV::TTLCompactionFilter filter_{expiry_clock_};
    std::filesystem::path dir_;
    std::unique_ptr<rocksdb::DB> db_;
};
}  // namespace

TEST_CASE("A flush outside recovery removes deleted keys", "[rocksdb-handler]")
{
    Store store;
    for (const char *key : {"deleted", "expired", "kept"})
    {
        store.Flush(key, RecordStatus::Normal, 10, kNoTtl, false);
        REQUIRE(store.Read(key).version_ == 10);
    }
    store.Flush("deleted", RecordStatus::Deleted, 20, kNoTtl, false);
    REQUIRE_FALSE(store.Read("deleted").found_);

    // An object whose TTL has passed is stored like any other.
    store.Flush("expired", RecordStatus::Normal, 21, 1000, false);
    const Stored expired = store.Read("expired");
    REQUIRE(expired.found_);
    REQUIRE_FALSE(expired.deleted_);
    REQUIRE(expired.version_ == 21);
    REQUIRE(expired.object_ == Store::Object(1000));

    store.Compact(UINT64_MAX - 1);
    REQUIRE_FALSE(store.Read("expired").found_);
    const Stored kept = store.Read("kept");
    REQUIRE(kept.found_);
    REQUIRE_FALSE(kept.deleted_);
    REQUIRE(kept.object_ == Store::Object(kNoTtl));
}

TEST_CASE("A flush during recovery stores deletes with their timestamp",
          "[rocksdb-handler]")
{
    Store store;
    store.Flush("deleted", RecordStatus::Normal, 10, kNoTtl, true);
    store.Flush("deleted", RecordStatus::Deleted, 20, kNoTtl, true);
    const Stored deleted = store.Read("deleted");
    REQUIRE(deleted.found_);
    REQUIRE(deleted.deleted_);
    REQUIRE(deleted.version_ == 20);
    REQUIRE(deleted.object_.empty());

    // A later write of the key replaces the stored delete.
    store.Flush("deleted", RecordStatus::Normal, 30, kNoTtl, false);
    REQUIRE_FALSE(store.Read("deleted").deleted_);
    REQUIRE(store.Read("deleted").version_ == 30);
}

TEST_CASE("A compaction drops what has expired by the expiry clock",
          "[rocksdb-handler]")
{
    Store store;
    // Commit timestamps are in microseconds: this one is just after 2000 ms.
    store.Flush("deleted", RecordStatus::Deleted, 2'000'001, kNoTtl, true);
    store.Flush("expired", RecordStatus::Normal, 10, 2001, true);

    // Both are long past by the machine's clock. 0: nothing expires.
    for (const uint64_t clock : {0, 2000})
    {
        store.Compact(clock);
        REQUIRE(store.Read("deleted").deleted_);
        REQUIRE(store.Read("expired").found_);
    }
    store.Compact(2001);
    REQUIRE_FALSE(store.Read("deleted").found_);
    REQUIRE_FALSE(store.Read("expired").found_);
}

TEST_CASE("A compaction keeps a delete that carries no expiration time",
          "[rocksdb-handler]")
{
    // The deleted flag and a commit timestamp.
    std::string value(sizeof(int8_t) + sizeof(int64_t), '\0');
    value[0] = 1;
    REQUIRE_FALSE(EloqKV::TTLCompactionFilter::Expired(value, UINT64_MAX - 1));
}
