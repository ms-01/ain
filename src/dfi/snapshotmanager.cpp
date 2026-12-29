#include <dfi/snapshotmanager.h>

#include <dfi/accountshistory.h>
#include <dfi/masternodes.h>
#include <dfi/vaulthistory.h>

static std::shared_ptr<const leveldb::Snapshot> MakeManagedSnapshot(const std::shared_ptr<CDBWrapper> &db,
                                                                    const leveldb::Snapshot *rawSnapshot) {
    if (!db || !rawSnapshot) {
        return nullptr;
    }
    return std::shared_ptr<const leveldb::Snapshot>(rawSnapshot, [db](const leveldb::Snapshot *snap) {
        if (snap) {
            db->ReleaseSnapshot(snap);
        }
    });
}

SnapshotCollection GetSnapshots() {
    return psnapshotManager->GetSnapshots();
}

SnapshotCollection CSnapshotManager::GetSnapshots() {
    if (auto currentSnapshots = GetCurrentSnapshots()) {
        return std::move(*currentSnapshots);
    }
    return GetGlobalSnapshots();
}

std::optional<SnapshotCollection> CSnapshotManager::GetCurrentSnapshots() {
    std::unique_lock lock(mtx);

    if (!currentViewSnapshot || (historyDB && !currentHistorySnapshot) || (vaultDB && !currentVaultSnapshot)) {
        return {};
    }

    auto [changed, snapshotDB] = CheckoutViewSnapshot();
    auto viewSnapshot = std::make_unique<CCustomCSView>(snapshotDB, changed);

    std::unique_ptr<CAccountHistoryStorage> historySnapshot{};
    if (historyDB) {
        auto snapshot = CheckoutHistorySnapshot();
        historySnapshot = std::make_unique<CAccountHistoryStorage>(historyDB, snapshot);
    }

    std::unique_ptr<CVaultHistoryStorage> vaultSnapshot{};
    if (vaultDB) {
        auto snapshot = CheckoutVaultSnapshot();
        vaultSnapshot = std::make_unique<CVaultHistoryStorage>(vaultDB, snapshot);
    }

    return std::make_tuple(std::move(viewSnapshot), std::move(historySnapshot), std::move(vaultSnapshot));
}

SnapshotCollection CSnapshotManager::GetGlobalSnapshots() {
    // Same lock order as ConnectBlock
    LOCK(cs_main);
    std::unique_lock lock(mtx);

    auto [changed, snapshotDB] = GetGlobalViewSnapshot();
    auto viewSnapshot = std::make_unique<CCustomCSView>(snapshotDB, changed);

    std::unique_ptr<CAccountHistoryStorage> historySnapshot{};
    if (historyDB) {
        auto snapshot = GetGlobalHistorySnapshot();
        historySnapshot = std::make_unique<CAccountHistoryStorage>(historyDB, snapshot);
    }

    std::unique_ptr<CVaultHistoryStorage> vaultSnapshot{};
    if (vaultDB) {
        auto snapshot = GetGlobalVaultSnapshot();
        vaultSnapshot = std::make_unique<CVaultHistoryStorage>(vaultDB, snapshot);
    }

    return std::make_tuple(std::move(viewSnapshot), std::move(historySnapshot), std::move(vaultSnapshot));
}

CSnapshotManager::CSnapshotManager(std::unique_ptr<CCustomCSView> &otherViewDB,
                                   std::unique_ptr<CAccountHistoryStorage> &otherHistoryDB,
                                   std::unique_ptr<CVaultHistoryStorage> &otherVaultDB) {
    viewDB = otherViewDB->GetStorage().GetStorageLevelDB()->GetDB();

    // acindex index might be disabled
    if (otherHistoryDB) {
        historyDB = otherHistoryDB->GetStorage().GetDB();
    }

    // vault index index might be disabled
    if (otherVaultDB) {
        vaultDB = otherVaultDB->GetStorage().GetDB();
    }
}

template <typename T, typename U>
static void SetCurrentSnapshot(T &db, U &currentSnapshot, SnapshotType type, const CBlockIndex *block) {
    if (db) {
        db->Flush();
        // Wrap database snapshot in RAII handle
        auto snapshot = MakeManagedSnapshot(db->GetStorage().GetDB(), db->GetStorage().CreateLevelDBSnapshot());

        // Set current snapshot
        currentSnapshot = std::make_unique<CBlockSnapshot>(
            std::move(snapshot), MapKV{}, CBlockSnapshotKey{type, block->nHeight, block->GetBlockHash()});
    }
}

void CSnapshotManager::SetBlockSnapshots(CFlushableStorageKV &viewStorge,
                                         CAccountHistoryStorage *historyView,
                                         CVaultHistoryStorage *vaultView,
                                         const CBlockIndex *block,
                                         const bool nearTip) {
    std::unique_lock lock(mtx);

    // Drop current snapshots (releases underlying LevelDB snapshots once no callers hold them)
    currentViewSnapshot.reset();
    currentHistorySnapshot.reset();
    currentVaultSnapshot.reset();

    // Do not create current snapshots if snapshots are disabled or not near tip
    if (!gArgs.GetBoolArg("-enablesnapshots", DEFAULT_SNAPSHOT) || !nearTip) {
        return;
    }

    // Get view database snapshot and flushable storage changed map
    auto [changedView, rawSnapshotView] = viewStorge.CreateSnapshotData();
    auto snapshotView = MakeManagedSnapshot(viewDB, rawSnapshotView);

    // Set current view snapshot
    currentViewSnapshot = std::make_unique<CBlockSnapshot>(
        std::move(snapshotView), changedView, CBlockSnapshotKey{SnapshotType::VIEW, block->nHeight, block->GetBlockHash()});

    // Set current snapshots
    ::SetCurrentSnapshot(historyView, currentHistorySnapshot, SnapshotType::HISTORY, block);
    ::SetCurrentSnapshot(vaultView, currentVaultSnapshot, SnapshotType::VAULT, block);
}

std::pair<MapKV, std::unique_ptr<CStorageLevelDB>> CSnapshotManager::GetGlobalViewSnapshot() {
    // Get database snapshot and flushable storage changed map
    auto [changedMap, rawSnapshot] = pcustomcsview->GetStorage().CreateSnapshotData();
    auto managedSnapshot = MakeManagedSnapshot(viewDB, rawSnapshot);

    // Create checked out snapshot sharing ownership with currentViewSnapshot
    const auto blockIndex = ::ChainActive().Tip();
    CBlockSnapshotKey key{SnapshotType::VIEW, blockIndex->nHeight, blockIndex->GetBlockHash()};
    auto globalSnapshot = std::make_unique<CCheckedOutSnapshot>(managedSnapshot, key);

    // Replace current snapshot (old snapshot is released automatically once unused)
    currentViewSnapshot = std::make_unique<CBlockSnapshot>(std::move(managedSnapshot), changedMap, key);

    return {changedMap, std::make_unique<CStorageLevelDB>(viewDB, globalSnapshot)};
}

std::unique_ptr<CCheckedOutSnapshot> CSnapshotManager::GetGlobalHistorySnapshot() {
    paccountHistoryDB->Flush();
    auto managedSnapshot = MakeManagedSnapshot(historyDB, paccountHistoryDB->GetStorage().CreateLevelDBSnapshot());

    const auto blockIndex = ::ChainActive().Tip();
    CBlockSnapshotKey key{SnapshotType::HISTORY, blockIndex->nHeight, blockIndex->GetBlockHash()};
    auto globalSnapshot = std::make_unique<CCheckedOutSnapshot>(managedSnapshot, key);

    currentHistorySnapshot = std::make_unique<CBlockSnapshot>(std::move(managedSnapshot), MapKV{}, key);

    return globalSnapshot;
}

std::unique_ptr<CCheckedOutSnapshot> CSnapshotManager::GetGlobalVaultSnapshot() {
    pvaultHistoryDB->Flush();
    auto managedSnapshot = MakeManagedSnapshot(vaultDB, pvaultHistoryDB->GetStorage().CreateLevelDBSnapshot());

    const auto blockIndex = ::ChainActive().Tip();
    CBlockSnapshotKey key{SnapshotType::VAULT, blockIndex->nHeight, blockIndex->GetBlockHash()};
    auto globalSnapshot = std::make_unique<CCheckedOutSnapshot>(managedSnapshot, key);

    currentVaultSnapshot = std::make_unique<CBlockSnapshot>(std::move(managedSnapshot), MapKV{}, key);

    return globalSnapshot;
}

std::pair<MapKV, std::unique_ptr<CStorageLevelDB>> CSnapshotManager::CheckoutViewSnapshot() {
    auto snapshot = std::make_unique<CCheckedOutSnapshot>(currentViewSnapshot->GetManagedSnapshot(),
                                                          currentViewSnapshot->GetKey());
    return {currentViewSnapshot->GetChanged(), std::make_unique<CStorageLevelDB>(viewDB, snapshot)};
}

std::unique_ptr<CCheckedOutSnapshot> CSnapshotManager::CheckoutHistorySnapshot() {
    return std::make_unique<CCheckedOutSnapshot>(currentHistorySnapshot->GetManagedSnapshot(),
                                                 currentHistorySnapshot->GetKey());
}

std::unique_ptr<CCheckedOutSnapshot> CSnapshotManager::CheckoutVaultSnapshot() {
    return std::make_unique<CCheckedOutSnapshot>(currentVaultSnapshot->GetManagedSnapshot(),
                                                 currentVaultSnapshot->GetKey());
}

std::unique_ptr<CSnapshotManager> psnapshotManager;
