/**
 *    Copyright (C) 2025 EloqData Inc.
 *
 *    This program is free software: you can redistribute it and/or  modify
 *    it under either of the following two licenses:
 *    1. GNU Affero General Public License, version 3, as published by the Free
 *    Software Foundation.
 *    2. GNU General Public License as published by the Free Software
 *    Foundation; version 2 of the License.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    GNU Affero General Public License or GNU General Public License for more
 *    details.
 *
 *    You should have received a copy of the GNU Affero General Public License
 *    and GNU General Public License V2 along with this program.  If not, see
 *    <http://www.gnu.org/licenses/>.
 *
 */
#include "redis_connection_context.h"

#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "absl/strings/string_view.h"
#include "redis_command.h"
#include "redis_service.h"
#include "tx_util.h"

namespace EloqKV
{
namespace
{
absl::string_view ToAbslStringView(std::string_view value)
{
    return absl::string_view(value.data(), value.size());
}
}  // namespace

RedisConnectionContext::~RedisConnectionContext()
{
    // Fixme(zkl): risk of data race for subscribed_channels
    if (!subscribed_channels.empty() || !subscribed_patterns.empty())
    {
        DLOG(INFO) << "Connection: " << this
                   << " has subscribed channels or patterns, "
                      "unsubscribe them all";
        pub_sub_mgr->UnsubscribeAll(this);
    }

    if (txm)
    {
        AbortTx(txm);
    }

    RedisStats::IncrConnClosed();
}

void RedisConnectionContext::SubscribeChannel(std::string_view chan)
{
    assert(!subscribed_channels.contains(ToAbslStringView(chan)));
    subscribed_channels.emplace(std::string(chan));
}

void RedisConnectionContext::UnsubscribeChannel(std::string_view chan)
{
    assert(subscribed_channels.contains(ToAbslStringView(chan)));
    subscribed_channels.erase(ToAbslStringView(chan));
}

void RedisConnectionContext::SubscribePattern(std::string_view pattern)
{
    assert(!subscribed_patterns.contains(ToAbslStringView(pattern)));
    subscribed_patterns.emplace(std::string(pattern));
}

void RedisConnectionContext::UnsubscribePattern(std::string_view pattern)
{
    assert(subscribed_patterns.contains(ToAbslStringView(pattern)));
    subscribed_patterns.erase(ToAbslStringView(pattern));
}

int RedisConnectionContext::SubscriptionsCount() const
{
    return subscribed_channels.size() + subscribed_patterns.size();
}

brpc::RedisReply *RedisConnectionContext::GetOutput()
{
    return &output;
}

bool RedisConnectionContext::FlushOutput()
{
    butil::IOBufAppender appender;
    output.SerializeTo(&appender);
    butil::IOBuf sendbuf;
    appender.move_to(sendbuf);
    // Serialization copies the reply into IOBuf-owned storage. Drop the
    // source pointers before freeing their arena, even if Socket::Write fails
    // or queues the bytes for an asynchronous write.
    output.Reset();
    arena.clear();
    CHECK(!sendbuf.empty());
    brpc::Socket::WriteOptions wopt;
    wopt.ignore_eovercrowded = true;

    if (socket->Write(&sendbuf, &wopt) != 0)
    {
        LOG(WARNING) << "Fail to send reply to client: " << this;
        return false;
    }

    return true;
}

// Cache cursor content and return a hash key to fetch next.
uint64_t RedisConnectionContext::CacheScanCursor(const std::string_view cursor)
{
    // FNV-1a hash algorithm.
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < cursor.size(); ++i)
    {
        hash ^= cursor[i];
        hash *= 1099511628211ULL;
    }
    auto [iter, emplaced] =
        scan_cursors.emplace(hash, std::make_pair(cursor, 1));
    if (!emplaced)
    {
        iter->second.first = cursor;
        iter->second.second++;
    }

    scan_cursor_list.push_back(&(*iter));
    if (scan_cursor_list.size() > 100)
    {
        auto &pr = scan_cursor_list.front();

        if (pr->second.second > 1)
        {
            pr->second.second--;
        }
        else
        {
            scan_cursors.erase(pr->first);
        }

        scan_cursor_list.pop_front();
    }
    return hash;
}

std::pair<bool, const std::string *> RedisConnectionContext::FindScanCursor(
    uint64_t cursor_id) const
{
    auto iter = scan_cursors.find(cursor_id);
    if (iter != scan_cursors.end())
    {
        const std::string &cursor_content = iter->second.first;
        return {true, &cursor_content};
    }
    return {false, nullptr};
}

uint64_t RedisConnectionContext::CreateBucketScanCursor(
    std::unique_ptr<BucketScanCursor> scan_cursor)
{
    size_t scan_cursor_id = ++scan_cursor_cnt;
    scan_cursor->cursor_id_ = scan_cursor_id;

    auto iter = bucket_scan_cursors.find(db_id);
    if (iter == bucket_scan_cursors.end())
    {
        bucket_scan_cursors.emplace(db_id, std::move(scan_cursor));
    }
    else
    {
        iter->second = std::move(scan_cursor);
    }

    return scan_cursor_id;
}

void RedisConnectionContext::RemoveBucketScanCursor()
{
    bucket_scan_cursors.erase(db_id);
}

uint64_t RedisConnectionContext::UpdateBucketScanCursor()
{
    auto it = bucket_scan_cursors.find(db_id);
    if (it == bucket_scan_cursors.end())
    {
        assert(false);
        // No cursor to update for this DB. Avoid throwing; signal caller.
        return 0;
    }
    size_t scan_cursor_id = ++scan_cursor_cnt;
    it->second->cursor_id_ = scan_cursor_id;
    return scan_cursor_id;
}

void RedisConnectionContext::EnterNamespace(
    std::shared_ptr<NamespaceMetadata> meta)
{
    if (meta != ns_meta)
    {
        scan_cursor_list.clear();
        scan_cursors.clear();
        bucket_scan_cursors.clear();
    }

    ns_meta = std::move(meta);
    ns_id.clear();
    ns_epoch_ = 0;
    if (ns_meta == nullptr)
    {
        ns = kDefaultNamespace;
        return;
    }
    ns = ns_meta->ns_name;
    RefreshNamespacePrefix();
}

void RedisConnectionContext::LogOut()
{
    multi_transaction_handler.reset();
    in_multi_transaction = false;
    if (txm != nullptr)
    {
        AbortTx(txm);
        txm = nullptr;
    }
    authenticated = false;
    EnterNamespace(nullptr);
}

void RedisConnectionContext::RefreshNamespacePrefix()
{
    uint64_t epoch = ns_meta->epoch.load(std::memory_order_acquire);
    if (ns_id.empty() || epoch != ns_epoch_)
    {
        ns_id = NamespacePrefix::MakePrefix(ns_meta->encoded_id, epoch);
        ns_epoch_ = epoch;
    }
}

BucketScanCursor *RedisConnectionContext::FindBucketScanCursor(
    uint64_t cursor_id)
{
    auto iter = bucket_scan_cursors.find(db_id);
    if (iter == bucket_scan_cursors.end())
    {
        return nullptr;
    }

    if (iter->second->cursor_id_ != cursor_id)
    {
        return nullptr;
    }

    return iter->second.get();
}

}  // namespace EloqKV
