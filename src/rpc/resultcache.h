#ifndef DEFI_RPC_RESULTCACHE_H
#define DEFI_RPC_RESULTCACHE_H

#include <atomic>
#include <cstddef>
#include <dfi/balances.h>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <rpc/request.h>
#include <string>
#include <set>
#include <uint256.h>
#include <univalue.h>

struct CGetBurnInfoResult {
    CAmount burntDFI{};
    CAmount burntFee{};
    CAmount auctionFee{};
    CBalances burntTokens;
    CBalances dexfeeburn;
    CBalances paybackFee;
};

class RPCResultCache {
public:
    static constexpr size_t DEFAULT_MAX_ENTRIES = 1024;

    enum RPCCacheMode {
        None,
        Smart,
        All
    };

    explicit RPCResultCache(size_t maxEntries = DEFAULT_MAX_ENTRIES) : maxEntries(maxEntries) {}
    void Init(RPCCacheMode mode);
    std::optional<UniValue> TryGet(const JSONRPCRequest &request);
    const UniValue& Set(const JSONRPCRequest &request, const UniValue &value);
    bool InvalidateCaches(bool force = false);
    size_t Size() const;

private:
    struct CacheEntry {
        UniValue value;
        std::list<std::string>::iterator lruIt;
    };

    mutable AtomicMutex aMutex;
    std::set<std::string> smartModeList{};
    std::atomic<RPCCacheMode> mode{RPCCacheMode::None};
    size_t maxEntries{DEFAULT_MAX_ENTRIES};
    std::list<std::string> lruList{};
    std::map<std::string, CacheEntry> cacheMap{};
    int cacheHeight{0};

};

RPCResultCache& GetRPCResultCache();

int GetLastValidatedHeight();
void SetLastValidatedHeight(int height);

struct CMemoizedResultValue {
    int height;
    uint256 hash;
    std::variant<CGetBurnInfoResult> data;
};

class MemoizedResultCache {
public:
    static constexpr size_t DEFAULT_MAX_ENTRIES = 64;

    explicit MemoizedResultCache(size_t maxEntries = DEFAULT_MAX_ENTRIES) : maxEntries(maxEntries) {}
    void Init(RPCResultCache::RPCCacheMode mode);
    CMemoizedResultValue GetOrDefault(const JSONRPCRequest &request);
    void Set(const JSONRPCRequest &request, const CMemoizedResultValue &value);
    size_t Size() const;
private:
    struct CacheEntry {
        CMemoizedResultValue value;
        std::list<std::string>::iterator lruIt;
    };

    mutable AtomicMutex aMutex;
    size_t maxEntries{DEFAULT_MAX_ENTRIES};
    std::list<std::string> lruList{};
    std::map<std::string, CacheEntry> cacheMap{};
    std::atomic<RPCResultCache::RPCCacheMode> mode{RPCResultCache::RPCCacheMode::None};
};

MemoizedResultCache& GetMemoizedResultCache();

#endif //DEFI_RPC_RESULTCACHE_H
