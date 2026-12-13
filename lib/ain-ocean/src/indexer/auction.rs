use std::sync::Arc;

use ain_dftx::vault::PlaceAuctionBid;
use log::trace;

use super::Context;
use crate::{
    indexer::{Index, Result},
    model::VaultAuctionBatchHistory,
    storage::RepositoryOps,
    Services,
};

impl Index for PlaceAuctionBid {
    fn index(self, services: &Arc<Services>, ctx: &Context) -> Result<()> {
        trace!("[PlaceAuctionBid] Indexing...");

        let auction = VaultAuctionBatchHistory {
            from: self.from,
            amount: self.token_amount.amount,
            token_id: self.token_amount.token.0,
            block: ctx.block.clone(),
        };
        trace!("auction : {:?}", auction);

        let id = (
            self.vault_id,
            self.index.to_be_bytes(),
            ctx.block.height.to_be_bytes(),
            ctx.tx.txid,
        );
        services.auction.by_id.put(&id, &auction)
    }

    fn invalidate(&self, services: &Arc<Services>, ctx: &Context) -> Result<()> {
        trace!("[PlaceAuctionBid] Invalidating...");
        services.auction.by_id.delete(&(
            self.vault_id,
            self.index.to_be_bytes(),
            ctx.block.height.to_be_bytes(),
            ctx.tx.txid,
        ))
    }
}

#[cfg(test)]
mod tests {
    use ain_dftx::{balance::TokenBalanceVarInt, vault::PlaceAuctionBid};
    use bitcoin::{hashes::Hash, ScriptBuf, Txid, VarInt};

    use crate::{
        indexer::{
            test_helpers::{make_block_ctx, make_coinbase_vin, make_ctx, make_tx, TestServices},
            Index,
        },
        storage::RepositoryOps,
    };

    #[test]
    fn test_place_auction_bid_index_and_invalidate() {
        let env = TestServices::new("auction");
        let block = make_block_ctx(200, 7, 1_700_000_000);
        let tx = make_tx(11, vec![make_coinbase_vin()], vec![]);
        let ctx = make_ctx(block.clone(), tx.clone(), 0);

        let vault_id = Txid::from_byte_array([22u8; 32]);
        let bid = PlaceAuctionBid {
            vault_id,
            index: 3,
            from: ScriptBuf::from_bytes(vec![0x00, 0x14, 1, 2, 3]),
            token_amount: TokenBalanceVarInt {
                token: VarInt(5),
                amount: 123_456_789,
            },
        };

        bid.clone().index(&env.services, &ctx).unwrap();

        let id = (vault_id, 3u32.to_be_bytes(), 200u32.to_be_bytes(), tx.txid);
        let stored = env.services.auction.by_id.get(&id).unwrap().unwrap();
        assert_eq!(stored.token_id, 5);
        assert_eq!(stored.amount, 123_456_789);
        assert_eq!(stored.block.height, 200);

        bid.invalidate(&env.services, &ctx).unwrap();
        assert!(env.services.auction.by_id.get(&id).unwrap().is_none());
    }
}
