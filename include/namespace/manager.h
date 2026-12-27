#pragma once

#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

#include "namespace/token.h"
#include "rcu.h"

namespace EloqKV
{

/** A namespace as its connections see it. They share one object per token. */
struct NamespaceMetadata
{
    /**
     * @brief Raises the epoch, never lowers it: two flushes can end in the
     * other order than their transactions.
     * @param new_epoch An epoch that the storage has or had.
     */
    void RaiseEpoch(uint64_t new_epoch)
    {
        uint64_t current = epoch.load(std::memory_order_relaxed);
        while (current < new_epoch &&
               !epoch.compare_exchange_weak(
                   current, new_epoch, std::memory_order_release))
        {
        }
    }

    std::string ns_name;
    std::string encoded_id;
    NamespaceToken token;
    std::atomic<uint64_t> epoch{1};
    /**
     * Set once the token is replaced or the namespace is deleted, and never
     * cleared. A connection that entered the namespace with this object must
     * log in again.
     */
    std::atomic<bool> revoked_{false};
};

class INamespaceStorage
{
public:
    virtual ~INamespaceStorage() = default;
    virtual NamespaceToken GetToken(std::string_view ns) = 0;
    /**
     * @brief Finds the namespace of a token.
     * @param token The token.
     * @param[out] ns_id The namespace's encoded id.
     * @param[out] epoch The namespace's epoch.
     * @param on_found Called with the namespace's name after the other results
     * are set, and before the storage lets anyone change what was read. May be
     * null.
     * @return The namespace's name. Empty if the token has no namespace, or if
     * the storage could not be read.
     */
    virtual std::string ByToken(
        const NamespaceToken &token,
        std::string &ns_id,
        uint64_t &epoch,
        const std::function<void(const std::string &)> &on_found) = 0;
    virtual bool Add(std::string_view ns, const NamespaceToken &token) = 0;
    /**
     * @brief Gives a namespace a new token.
     * @param ns The namespace's name.
     * @param token The new token.
     * @param[out] old_token The token that this call has made invalid. Not
     * valid if there is none.
     * @return Whether the change is stored.
     */
    virtual bool Set(std::string_view ns,
                     const NamespaceToken &token,
                     NamespaceToken &old_token) = 0;
    /**
     * @brief Deletes a namespace.
     * @param ns The namespace's name.
     * @param[out] old_token The token that this call has made invalid.
     * @return Whether the change is stored.
     */
    virtual bool Del(std::string_view ns, NamespaceToken &old_token) = 0;
    virtual std::map<NamespaceToken, std::string> List() = 0;
    virtual void StartGCDaemon()
    {
    }
    virtual void StopGCDaemon()
    {
    }
};

struct StorageState
{
    std::map<NamespaceToken, std::string> token_to_ns;
    std::map<std::string, NamespaceToken, std::less<>> ns_to_token;
    std::map<std::string, std::string, std::less<>> ns_to_id;
    uint64_t next_id{2};
};

class MemoryNamespaceStorage : public INamespaceStorage
{
public:
    MemoryNamespaceStorage() = default;
    ~MemoryNamespaceStorage() override = default;

    bool Add(std::string_view ns, const NamespaceToken &token) override;
    bool Set(std::string_view ns,
             const NamespaceToken &token,
             NamespaceToken &old_token) override;
    bool Del(std::string_view ns, NamespaceToken &old_token) override;
    NamespaceToken GetToken(std::string_view ns) override;
    std::string ByToken(
        const NamespaceToken &token,
        std::string &ns_id,
        uint64_t &epoch,
        const std::function<void(const std::string &)> &on_found) override;
    std::map<NamespaceToken, std::string> List() override;

private:
    Rcu<StorageState> rcu_state_;
};

struct CacheState
{
    std::unordered_map<std::string, std::shared_ptr<NamespaceMetadata>>
        ns_metadata;
    std::map<NamespaceToken, std::shared_ptr<NamespaceMetadata>> token_metadata;
};

class NamespaceManager
{
public:
    NamespaceManager() = default;
    explicit NamespaceManager(std::unique_ptr<INamespaceStorage> storage);
    ~NamespaceManager() = default;

    NamespaceManager(const NamespaceManager &) = delete;
    NamespaceManager &operator=(const NamespaceManager &) = delete;
    NamespaceManager(NamespaceManager &&) = delete;
    NamespaceManager &operator=(NamespaceManager &&) = delete;

    bool Add(std::string_view ns, const NamespaceToken &token);
    bool Set(std::string_view ns, const NamespaceToken &token);
    bool Del(std::string_view ns);
    std::string Get(std::string_view ns) const;
    std::string GetByToken(const NamespaceToken &token) const;
    std::string GetByToken(const NamespaceToken &token,
                           std::string &ns_id) const;
    std::map<std::string, std::string, std::less<>> List() const;

    /**
     * @brief Returns the namespace of a token, from the cache if it is there.
     * @param token The token.
     * @return The namespace, or null if the token has none.
     */
    std::shared_ptr<NamespaceMetadata> GetMetadataByToken(
        const NamespaceToken &token) const;
    /**
     * @brief Tells the connections of a namespace that a flush has raised its
     * epoch. To be called after the flush has committed.
     * @param meta The namespace as the flushing connection sees it.
     * @param epoch The new epoch.
     */
    void RaiseEpoch(NamespaceMetadata &meta, uint64_t epoch) const;
    /**
     * @brief Drops the cached metadata of a token and marks it as revoked,
     * which ends the login of every connection that uses it. Connections that
     * logged in to the namespace with another token are not affected.
     * @param token A token that the storage no longer holds.
     */
    void RevokeToken(const NamespaceToken &token);

    void StartGCDaemon()
    {
        if (storage_)
            storage_->StartGCDaemon();
    }
    void StopGCDaemon()
    {
        if (storage_)
            storage_->StopGCDaemon();
    }

private:
    /**
     * @brief Caches a namespace that was read from the storage.
     * @param token The namespace's token.
     * @param ns_name The namespace's name.
     * @param ns_id The namespace's encoded id.
     * @param epoch The namespace's epoch.
     * @return The cached object.
     */
    std::shared_ptr<NamespaceMetadata> CacheMetadata(
        const NamespaceToken &token,
        const std::string &ns_name,
        const std::string &ns_id,
        uint64_t epoch) const;

    /**
     * @brief Returns the token that this server has cached for a namespace. It
     * is outdated if the token was replaced through another server. Read before
     * this server replaces the token or deletes the namespace, it is certainly
     * no longer valid afterwards, unless the new token is the same.
     * @param ns The namespace's name.
     * @return The token. Not valid if the namespace is not cached.
     */
    NamespaceToken CachedToken(std::string_view ns) const;

    std::unique_ptr<INamespaceStorage> storage_;
    mutable Rcu<CacheState> rcu_state_;
};

}  // namespace EloqKV
