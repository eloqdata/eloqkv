/**
 * @file namespace_manager_test.cpp
 * @brief The cached epoch of a namespace when logins and flushes overlap.
 * No server is needed: FakeStorage stands for the namespace table.
 */

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include "namespace/manager.h"

using EloqKV::NamespaceManager;
using EloqKV::NamespaceToken;

namespace
{
/** One namespace, "ns", whose stored values a test sets directly. */
class FakeStorage : public EloqKV::INamespaceStorage
{
public:
    NamespaceToken GetToken(std::string_view) override
    {
        return token_;
    }

    std::string ByToken(
        const NamespaceToken &token,
        std::string &ns_id,
        uint64_t &epoch,
        const std::function<void(const std::string &)> &on_found) override
    {
        if (!readable_ || !(token == token_))
        {
            return "";
        }
        ns_id = id_;
        epoch = epoch_;
        if (on_found)
        {
            on_found("ns");
        }
        // The read locks are gone: whoever waited for them goes on.
        if (std::function<void()> waiting = std::move(waiting_))
        {
            waiting_ = nullptr;
            waiting();
        }
        return "ns";
    }

    bool Add(std::string_view, const NamespaceToken &) override
    {
        return false;
    }

    bool Set(std::string_view,
             const NamespaceToken &token,
             NamespaceToken &old_token) override
    {
        old_token = token == token_ ? NamespaceToken() : token_;
        token_ = token;
        RunCommitted();
        return true;
    }

    bool Del(std::string_view, NamespaceToken &old_token) override
    {
        old_token = token_;
        token_ = EloqKV::GenerateRandomToken();  // No client knows it.
        RunCommitted();
        return true;
    }

    std::map<NamespaceToken, std::string> List() override
    {
        return {{token_, "ns"}};
    }

    NamespaceToken token_{EloqKV::GenerateRandomToken()};
    std::string id_{"1"};
    uint64_t epoch_{5};
    bool readable_{true};
    /** Runs once, right after the next read has ended. */
    std::function<void()> waiting_;
    /** Runs once, after the next change is stored and before the manager is
     * told. */
    std::function<void()> committed_;

private:
    void RunCommitted()
    {
        if (std::function<void()> committed = std::move(committed_))
        {
            committed_ = nullptr;
            committed();
        }
    }
};

/** A manager and the storage that it owns. */
struct Fixture
{
    Fixture()
    {
        auto owned = std::make_unique<FakeStorage>();
        storage_ = owned.get();
        manager_ = std::make_unique<NamespaceManager>(std::move(owned));
    }

    /**
     * @brief What a FLUSHDB does: raises the stored epoch, then the cached one.
     * @param meta The namespace as the flushing connection sees it.
     */
    void Flush(EloqKV::NamespaceMetadata &meta)
    {
        manager_->RaiseEpoch(meta, ++storage_->epoch_);
    }

    FakeStorage *storage_{nullptr};
    std::unique_ptr<NamespaceManager> manager_;
};
}  // namespace

TEST_CASE("a flush that ends during a login reaches the new connection")
{
    Fixture f;
    auto old_meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    REQUIRE(old_meta->epoch == 5);
    const NamespaceToken new_token = EloqKV::GenerateRandomToken();
    REQUIRE(f.manager_->Set("ns", new_token));

    // A connection that logged in with the old token is flushing while a client
    // logs in with the new one.
    f.storage_->waiting_ = [&] { f.Flush(*old_meta); };
    auto new_meta = f.manager_->GetMetadataByToken(new_token);
    REQUIRE(new_meta != old_meta);
    REQUIRE(f.storage_->epoch_ == 6);
    REQUIRE(new_meta->epoch == 6);
    REQUIRE(old_meta->epoch == 6);
}

TEST_CASE("the cached epoch only rises")
{
    Fixture f;
    auto meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    // Two flushes that end in the other order than they committed.
    f.manager_->RaiseEpoch(*meta, 7);
    f.manager_->RaiseEpoch(*meta, 6);
    REQUIRE(meta->epoch == 7);
}

TEST_CASE("connections with the new token replace those with the old one")
{
    Fixture f;
    const NamespaceToken old_token = f.storage_->token_;
    auto old_meta = f.manager_->GetMetadataByToken(old_token);
    // The storage has the new token, but the cache was not told yet.
    f.storage_->token_ = EloqKV::GenerateRandomToken();
    auto new_meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    REQUIRE(new_meta != old_meta);
    REQUIRE(f.manager_->GetMetadataByToken(old_token) == nullptr);
    REQUIRE(f.manager_->GetMetadataByToken(f.storage_->token_) == new_meta);
    REQUIRE(old_meta->revoked_);
    REQUIRE_FALSE(new_meta->revoked_);
}

TEST_CASE("a new token ends the logins with the old one only")
{
    Fixture f;
    auto old_meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    const NamespaceToken new_token = EloqKV::GenerateRandomToken();
    std::shared_ptr<EloqKV::NamespaceMetadata> new_meta;
    // A client logs in with the new token before the cache is told about it.
    f.storage_->committed_ = [&]
    { new_meta = f.manager_->GetMetadataByToken(new_token); };
    REQUIRE(f.manager_->Set("ns", new_token));
    REQUIRE(old_meta->revoked_);
    REQUIRE_FALSE(new_meta->revoked_);
    REQUIRE(f.manager_->GetMetadataByToken(new_token) == new_meta);
}

TEST_CASE("a slow refresh does not end logins with a newer token")
{
    Fixture f;
    auto old_meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    const NamespaceToken newest = EloqKV::GenerateRandomToken();
    std::shared_ptr<EloqKV::NamespaceMetadata> newest_meta;
    // Before the first refresh tells the cache, a second one completes and a
    // client logs in with its token.
    f.storage_->committed_ = [&]
    {
        REQUIRE(f.manager_->Set("ns", newest));
        newest_meta = f.manager_->GetMetadataByToken(newest);
    };
    REQUIRE(f.manager_->Set("ns", EloqKV::GenerateRandomToken()));
    REQUIRE(old_meta->revoked_);
    REQUIRE_FALSE(newest_meta->revoked_);
    REQUIRE(f.manager_->GetMetadataByToken(newest) == newest_meta);
}

TEST_CASE("a slow deletion does not end logins to a recreated namespace")
{
    Fixture f;
    auto old_meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    std::shared_ptr<EloqKV::NamespaceMetadata> new_meta;
    // Before the deletion tells the cache, the namespace is created again and a
    // client logs in to it.
    f.storage_->committed_ = [&]
    {
        f.storage_->token_ = EloqKV::GenerateRandomToken();
        f.storage_->id_ = "2";
        new_meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    };
    REQUIRE(f.manager_->Del("ns"));
    REQUIRE(old_meta->revoked_);
    REQUIRE_FALSE(new_meta->revoked_);
    REQUIRE(f.manager_->GetMetadataByToken(f.storage_->token_) == new_meta);
}

TEST_CASE("a change also ends logins with a token replaced elsewhere")
{
    const bool deletes = GENERATE(false, true);
    Fixture f;
    auto old_meta = f.manager_->GetMetadataByToken(f.storage_->token_);

    // Another server replaces the token, which this one does not learn.
    f.storage_->token_ = EloqKV::GenerateRandomToken();
    REQUIRE_FALSE(old_meta->revoked_);

    REQUIRE((deletes ? f.manager_->Del("ns")
                     : f.manager_->Set("ns", EloqKV::GenerateRandomToken())));
    REQUIRE(old_meta->revoked_);
    REQUIRE(f.manager_->GetMetadataByToken(old_meta->token) == nullptr);
}

TEST_CASE("setting the same token again ends no login")
{
    Fixture f;
    auto meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    REQUIRE(f.manager_->Set("ns", f.storage_->token_));
    REQUIRE_FALSE(meta->revoked_);
    REQUIRE(f.manager_->GetMetadataByToken(meta->token) == meta);
}

TEST_CASE("a flush does not reach a namespace created again under its name")
{
    Fixture f;
    auto old_meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    f.manager_->RevokeToken(f.storage_->token_);
    f.storage_->token_ = EloqKV::GenerateRandomToken();
    f.storage_->id_ = "2";
    f.storage_->epoch_ = 1;
    auto new_meta = f.manager_->GetMetadataByToken(f.storage_->token_);
    f.manager_->RaiseEpoch(*old_meta, 6);
    REQUIRE(new_meta->epoch == 1);
}

TEST_CASE("a namespace that cannot be read is not cached")
{
    Fixture f;
    f.storage_->readable_ = false;
    REQUIRE(f.manager_->GetMetadataByToken(f.storage_->token_) == nullptr);
    f.storage_->readable_ = true;
    REQUIRE(f.manager_->GetMetadataByToken(f.storage_->token_)->epoch == 5);
}
