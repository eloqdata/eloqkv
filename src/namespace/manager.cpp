#include "namespace/manager.h"

#include <memory>

#include "b255.h"
#include "token.h"

namespace EloqKV
{

// ==========================================
// MemoryNamespaceStorage Implementation
// ==========================================

bool MemoryNamespaceStorage::Add(std::string_view ns,
                                 const NamespaceToken &token)
{
    return rcu_state_.Update(
        [&](StorageState &new_state) -> bool
        {
            auto it_ns = new_state.ns_to_token.find(ns);
            if (it_ns != new_state.ns_to_token.end())
            {
                return it_ns->second == token;
            }
            if (new_state.token_to_ns.find(token) !=
                new_state.token_to_ns.end())
            {
                return false;
            }
            new_state.token_to_ns.emplace(token, ns);
            new_state.ns_to_token.emplace(ns, token);
            uint64_t id = ++new_state.next_id;
            new_state.ns_to_id.emplace(ns, b255prefix(id));
            return true;
        });
}

bool MemoryNamespaceStorage::Set(std::string_view ns,
                                 const NamespaceToken &token,
                                 NamespaceToken &old_token)
{
    old_token = NamespaceToken();
    return rcu_state_.Update(
        [&](StorageState &new_state) -> bool
        {
            auto it_token = new_state.token_to_ns.find(token);
            if (it_token != new_state.token_to_ns.end() &&
                it_token->second != ns)
            {
                return false;
            }

            auto it_ns = new_state.ns_to_token.find(ns);
            if (it_ns != new_state.ns_to_token.end())
            {
                if (it_ns->second == token)
                {
                    return true;
                }
                old_token = it_ns->second;
                new_state.token_to_ns.erase(old_token);
                it_ns->second = token;
                new_state.token_to_ns.emplace(token, ns);
                return true;
            }

            new_state.token_to_ns.emplace(token, ns);
            new_state.ns_to_token.emplace(ns, token);
            uint64_t id = ++new_state.next_id;
            new_state.ns_to_id.emplace(ns, b255prefix(id));
            return true;
        });
}

bool MemoryNamespaceStorage::Del(std::string_view ns, NamespaceToken &old_token)
{
    old_token = NamespaceToken();
    return rcu_state_.Update(
        [&](StorageState &new_state) -> bool
        {
            auto it_ns = new_state.ns_to_token.find(ns);
            if (it_ns != new_state.ns_to_token.end())
            {
                old_token = it_ns->second;
                new_state.token_to_ns.erase(old_token);
                new_state.ns_to_id.erase(std::string(ns));
                new_state.ns_to_token.erase(std::string(ns));
                return true;
            }
            return false;
        });
}

NamespaceToken MemoryNamespaceStorage::GetToken(std::string_view ns)
{
    auto current_state = rcu_state_.Read();
    if (current_state)
    {
        auto it = current_state->ns_to_token.find(ns);
        if (it != current_state->ns_to_token.end())
        {
            return it->second;
        }
    }
    return NamespaceToken();
}

std::string MemoryNamespaceStorage::ByToken(
    const NamespaceToken &token,
    std::string &ns_id,
    uint64_t &epoch,
    const std::function<void(const std::string &)> &on_found)
{
    ns_id = "";
    epoch = 1;
    auto current_state = rcu_state_.Read();
    if (current_state)
    {
        auto it = current_state->token_to_ns.find(token);
        if (it != current_state->token_to_ns.end())
        {
            auto it_id = current_state->ns_to_id.find(it->second);
            if (it_id != current_state->ns_to_id.end())
            {
                ns_id = it_id->second;
            }
            if (on_found)
            {
                on_found(it->second);
            }
            return it->second;
        }
    }
    return "";
}

std::map<NamespaceToken, std::string> MemoryNamespaceStorage::List()
{
    auto current_state = rcu_state_.Read();
    if (current_state)
    {
        return current_state->token_to_ns;
    }
    return {};
}

// ==========================================
// NamespaceManager Implementation
// ==========================================

NamespaceManager::NamespaceManager(std::unique_ptr<INamespaceStorage> storage)
    : storage_(std::move(storage))
{
}

bool NamespaceManager::Add(std::string_view ns, const NamespaceToken &token)
{
    if (storage_)
    {
        return storage_->Add(ns, token);
    }
    return false;
}

bool NamespaceManager::Set(std::string_view ns, const NamespaceToken &token)
{
    if (storage_)
    {
        const NamespaceToken cached_token = CachedToken(ns);
        NamespaceToken old_token;
        bool ok = storage_->Set(ns, token, old_token);
        if (ok && old_token.valid)
        {
            RevokeToken(old_token);
        }
        if (ok && cached_token.valid && !(cached_token == token))
        {
            RevokeToken(cached_token);
        }
        return ok;
    }
    return false;
}

bool NamespaceManager::Del(std::string_view ns)
{
    if (storage_)
    {
        const NamespaceToken cached_token = CachedToken(ns);
        NamespaceToken old_token;
        bool ok = storage_->Del(ns, old_token);
        if (ok && old_token.valid)
        {
            RevokeToken(old_token);
        }
        if (ok && cached_token.valid)
        {
            RevokeToken(cached_token);
        }
        return ok;
    }
    return false;
}

std::string NamespaceManager::Get(std::string_view ns) const
{
    if (storage_)
    {
        return storage_->GetToken(ns).ToString();
    }
    return "";
}

std::string NamespaceManager::GetByToken(const NamespaceToken &token) const
{
    std::string ns_id;
    return GetByToken(token, ns_id);
}

std::string NamespaceManager::GetByToken(const NamespaceToken &token,
                                         std::string &ns_id) const
{
    if (storage_)
    {
        uint64_t dummy_epoch = 1;
        return storage_->ByToken(token, ns_id, dummy_epoch, nullptr);
    }
    ns_id = "";
    return "";
}

std::map<std::string, std::string, std::less<>> NamespaceManager::List() const
{
    std::map<std::string, std::string, std::less<>> result;
    if (storage_)
    {
        for (auto &pair : storage_->List())
        {
            result.emplace(pair.first.ToString(), pair.second);
        }
    }
    return result;
}

std::shared_ptr<NamespaceMetadata> NamespaceManager::GetMetadataByToken(
    const NamespaceToken &token) const
{
    auto current_state = rcu_state_.Read();
    if (current_state)
    {
        auto it = current_state->token_metadata.find(token);
        if (it != current_state->token_metadata.end())
        {
            return it->second;
        }
    }

    std::shared_ptr<NamespaceMetadata> meta;
    if (storage_)
    {
        std::string ns_id;
        uint64_t epoch = 1;
        // Cached while the storage still holds what it read. A flush that ends
        // later finds the entry and raises its epoch (RaiseEpoch). If the entry
        // were made after the read, such a flush could end in between and the
        // cache would keep the old epoch, whose keys are being deleted.
        storage_->ByToken(
            token,
            ns_id,
            epoch,
            [&](const std::string &ns_name)
            { meta = CacheMetadata(token, ns_name, ns_id, epoch); });
    }
    return meta;
}

std::shared_ptr<NamespaceMetadata> NamespaceManager::CacheMetadata(
    const NamespaceToken &token,
    const std::string &ns_name,
    const std::string &ns_id,
    uint64_t epoch) const
{
    return rcu_state_.Update(
        [&](CacheState &new_state) -> std::shared_ptr<NamespaceMetadata>
        {
            auto it = new_state.token_metadata.find(token);
            if (it != new_state.token_metadata.end())
            {
                it->second->RaiseEpoch(epoch);
                return it->second;
            }

            auto meta = std::make_shared<NamespaceMetadata>();
            meta->ns_name = ns_name;
            meta->encoded_id = ns_id;
            meta->token = token;
            meta->epoch.store(epoch);

            // One entry per namespace, so that a flush reaches all connections
            // through its name. An entry of another token is outdated: the
            // storage has just named this one.
            auto [ns_it, inserted] = new_state.ns_metadata.try_emplace(ns_name);
            if (!inserted)
            {
                ns_it->second->revoked_.store(true, std::memory_order_release);
                new_state.token_metadata.erase(ns_it->second->token);
            }
            ns_it->second = meta;
            new_state.token_metadata.try_emplace(token, meta);
            return meta;
        });
}

void NamespaceManager::RaiseEpoch(NamespaceMetadata &meta, uint64_t epoch) const
{
    meta.RaiseEpoch(epoch);
    // If the token was replaced during the flush, connections with the new one
    // use another object. A namespace that was created again under the same
    // name has another id and epochs of its own.
    auto current_state = rcu_state_.Read();
    auto it = current_state->ns_metadata.find(meta.ns_name);
    if (it != current_state->ns_metadata.end() &&
        it->second->encoded_id == meta.encoded_id)
    {
        it->second->RaiseEpoch(epoch);
    }
}

NamespaceToken NamespaceManager::CachedToken(std::string_view ns) const
{
    auto current_state = rcu_state_.Read();
    auto it = current_state->ns_metadata.find(std::string(ns));
    return it != current_state->ns_metadata.end() ? it->second->token
                                                  : NamespaceToken();
}

void NamespaceManager::RevokeToken(const NamespaceToken &token)
{
    rcu_state_.Update(
        [&](CacheState &new_state)
        {
            auto it = new_state.token_metadata.find(token);
            if (it == new_state.token_metadata.end())
            {
                return;
            }
            it->second->revoked_.store(true, std::memory_order_release);
            // By now the name may belong to a newer token's entry.
            auto ns_it = new_state.ns_metadata.find(it->second->ns_name);
            if (ns_it != new_state.ns_metadata.end() &&
                ns_it->second == it->second)
            {
                new_state.ns_metadata.erase(ns_it);
            }
            new_state.token_metadata.erase(it);
        });
}

}  // namespace EloqKV
