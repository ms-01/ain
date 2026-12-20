#include <rpc/resultcache.h>
#include <rpc/util.h>
#include <logging.h>
#include <validation.h>

void RPCResultCache::Init(RPCCacheMode mode) {
    std::unique_lock l{aMutex};
    this->mode.store(mode, std::memory_order_release);
}

size_t RPCResultCache::Size() const {
    std::unique_lock l{aMutex};
    return cacheMap.size();
}

std::string GetKey(const JSONRPCRequest &request) {
    std::stringstream ss;
    ss << request.strMethod << '/' << request.authUser << '/' << request.params.write();
    return ss.str();
}

bool RPCResultCache::InvalidateCaches(bool force) {
    std::unique_lock l{aMutex};
    auto height = GetLastValidatedHeight();
    if (force || cacheHeight != height) {
        LogPrint(BCLog::RPCCACHE, "RPCCache: clear\n");
        if (!cacheMap.empty()) {
            cacheMap.clear();
            lruList.clear();
        }
        cacheHeight = height;
        return true;
    }
    return false;
}

std::optional<UniValue> RPCResultCache::TryGet(const JSONRPCRequest &request) {
    auto cacheMode = mode.load(std::memory_order_acquire);
    if (cacheMode == RPCCacheMode::None) return {};
    if (cacheMode == RPCCacheMode::Smart &&
        smartModeList.find(request.strMethod) == smartModeList.end()) return {};
    auto key = GetKey(request);
    {
        std::unique_lock l{aMutex};
        if (auto res = cacheMap.find(key); res != cacheMap.end()) {
            lruList.splice(lruList.begin(), lruList, res->second.lruIt);
            if (LogAcceptCategory(BCLog::RPCCACHE)) {
                LogPrint(BCLog::RPCCACHE, "RPCCache: hit: key: %d/%s, val: %s\n", cacheHeight, key, res->second.value.write());
            }
            return res->second.value;
        }
    }
    return {};
}

const UniValue& RPCResultCache::Set(const JSONRPCRequest &request, const UniValue &value) {
    auto cacheMode = mode.load(std::memory_order_acquire);
    if (cacheMode == RPCCacheMode::None) return value;
    if (cacheMode == RPCCacheMode::Smart &&
        smartModeList.find(request.strMethod) == smartModeList.end()) return value;
    if (maxEntries == 0) return value;
    auto key = GetKey(request);
    {
        std::unique_lock l{aMutex};
        if (LogAcceptCategory(BCLog::RPCCACHE)) {
            LogPrint(BCLog::RPCCACHE, "RPCCache: set: key: %d/%s, val: %s\n", cacheHeight, key, value.write());
        }
        if (auto res = cacheMap.find(key); res != cacheMap.end()) {
            res->second.value = value;
            lruList.splice(lruList.begin(), lruList, res->second.lruIt);
        } else {
            if (cacheMap.size() >= maxEntries) {
                cacheMap.erase(lruList.back());
                lruList.pop_back();
            }
            lruList.push_front(key);
            cacheMap.emplace(std::move(key), CacheEntry{value, lruList.begin()});
        }
    }
    return value;
}

// Note: We initialize all the globals in the init phase. So, it's safe. Otherwise,
// static init is undefined behavior when multiple threads init them at the same time.
RPCResultCache& GetRPCResultCache() {
    static RPCResultCache g_rpcResultCache;
    return g_rpcResultCache;
}

static std::atomic<int> g_lastValidatedHeight{0};

int GetLastValidatedHeight() {
    auto res = g_lastValidatedHeight.load(std::memory_order_acquire);
    return res;
}

void SetLastValidatedHeight(int height) {
    LogPrint(BCLog::RPCCACHE, "RPCCache: set height: %d\n", height);
    g_lastValidatedHeight.store(height, std::memory_order_release);
    GetRPCResultCache().InvalidateCaches();
}

void MemoizedResultCache::Init(RPCResultCache::RPCCacheMode mode) {
    std::unique_lock l{aMutex};
    this->mode.store(mode, std::memory_order_release);
}

size_t MemoizedResultCache::Size() const {
    std::unique_lock l{aMutex};
    return cacheMap.size();
}

CMemoizedResultValue MemoizedResultCache::GetOrDefault(const JSONRPCRequest &request) {
    if (mode.load(std::memory_order_acquire) == RPCResultCache::RPCCacheMode::None) return {};
    auto key = GetKey(request);
    CMemoizedResultValue val;
    bool found = false;
    {
        std::unique_lock l{aMutex};
        if (auto res = cacheMap.find(key); res != cacheMap.end()) {
            lruList.splice(lruList.begin(), lruList, res->second.lruIt);
            val = res->second.value;
            found = true;
        }
    }
    if (!found) return {};

    // Check active-chain membership outside aMutex to preserve cs_main -> aMutex lock order.
    {
        LOCK(cs_main);
        const CBlockIndex* pindex = LookupBlockIndex(val.hash);
        if (!pindex || !::ChainActive().Contains(pindex))
            return {};
    }

    if (LogAcceptCategory(BCLog::RPCCACHE)) {
        LogPrint(BCLog::RPCCACHE, "RPCCache: hit: key: %d/%s\n", val.height, key);
    }
    return val;
}

void MemoizedResultCache::Set(const JSONRPCRequest &request, const CMemoizedResultValue &value) {
    if (mode.load(std::memory_order_acquire) == RPCResultCache::RPCCacheMode::None) return;
    if (maxEntries == 0) return;
    auto key = GetKey(request);
    {
        std::unique_lock l{aMutex};
        if (LogAcceptCategory(BCLog::RPCCACHE)) {
            LogPrint(BCLog::RPCCACHE, "RPCCache: set: key: %d/%s\n", value.height, key);
        }
        if (auto res = cacheMap.find(key); res != cacheMap.end()) {
            res->second.value = value;
            lruList.splice(lruList.begin(), lruList, res->second.lruIt);
        } else {
            if (cacheMap.size() >= maxEntries) {
                cacheMap.erase(lruList.back());
                lruList.pop_back();
            }
            lruList.push_front(key);
            cacheMap.emplace(std::move(key), CacheEntry{value, lruList.begin()});
        }
    }
}

// Note: We initialize all the globals in the init phase. So, it's safe. Otherwise,
// static init is undefined behavior when multiple threads init them at the same time.
MemoizedResultCache& GetMemoizedResultCache() {
    static MemoizedResultCache g_memoizedResultCache;
    return g_memoizedResultCache;
}
