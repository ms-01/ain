// Copyright 2019-2022 PureStake Inc.
// This file is part of Moonbeam.

// Moonbeam is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

// Moonbeam is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License
// along with Moonbeam.  If not, see <http://www.gnu.org/licenses/>.

use std::{collections::btree_map::BTreeMap, vec, vec::Vec};

use crate::trace::{
    tracing::{
        runtime::{Capture, ExitReason},
        Event, GasometerEvent, Listener as ListenerT, RuntimeEvent, StepEventFilter,
    },
    types::{convert_memory, single::RawStepLog, ContextType},
};
use ethereum_types::{H160, H256};

#[derive(Debug)]
pub struct Listener {
    disable_storage: bool,
    disable_memory: bool,
    disable_stack: bool,
    new_context: bool,
    context_stack: Vec<Context>,
    pub struct_logs: Vec<RawStepLog>,
    pub return_value: Vec<u8>,
    pub final_gas: u64,
    pub remaining_memory_usage: Option<usize>,
    pub exec_flag: bool,
}

#[derive(Debug)]
struct Context {
    storage_cache: BTreeMap<H256, H256>,
    address: H160,
    current_step: Option<Step>,
    global_storage_changes: BTreeMap<H160, BTreeMap<H256, H256>>,
}

#[derive(Debug)]
struct Step {
    /// Current opcode.
    opcode: Vec<u8>,
    /// Depth of the context.
    depth: usize,
    /// Remaining gas.
    gas: u64,
    /// Gas cost of the following opcode.
    gas_cost: u64,
    /// Program counter position.
    position: usize,
    /// EVM memory copy (if not disabled).
    memory: Option<Vec<u8>>,
    /// EVM stack copy (if not disabled).
    stack: Option<Vec<H256>>,
}

impl Listener {
    pub fn new(
        disable_storage: bool,
        disable_memory: bool,
        disable_stack: bool,
        raw_max_memory_usage: usize,
    ) -> Self {
        Self {
            disable_storage,
            disable_memory,
            disable_stack,
            remaining_memory_usage: Some(raw_max_memory_usage),
            struct_logs: vec![],
            return_value: vec![],
            final_gas: 0,
            new_context: false,
            context_stack: vec![],
            exec_flag: false,
        }
    }

    /// Called at the end of each transaction when tracing.
    /// Allow to insert execution flag from executor.
    pub fn finish_transaction(&mut self, flag: bool, used_gas: u64) {
        self.exec_flag = flag;
        self.final_gas = used_gas;
    }

    pub fn gasometer_event(&mut self, event: GasometerEvent) {
        match event {
            GasometerEvent::RecordTransaction { cost, .. } => {
                // First event of a transaction.
                // Next step will be the first context.
                self.new_context = true;
                self.final_gas = cost;
            }
            GasometerEvent::RecordCost { cost, snapshot } => {
                if let Some(context) = self.context_stack.last_mut() {
                    // Register opcode cost. (ignore costs not between Step and StepResult)
                    if let Some(step) = &mut context.current_step {
                        step.gas = snapshot.gas();
                        step.gas_cost = cost;
                    }

                    self.final_gas = snapshot.used_gas;
                }
            }
            GasometerEvent::RecordDynamicCost {
                gas_cost, snapshot, ..
            } => {
                if let Some(context) = self.context_stack.last_mut() {
                    // Register opcode cost. (ignore costs not between Step and StepResult)
                    if let Some(step) = &mut context.current_step {
                        step.gas = snapshot.gas();
                        step.gas_cost = gas_cost;
                    }

                    self.final_gas = snapshot.used_gas;
                }
            }
            // We ignore other kinds of message if any (new ones may be added in the future).
            #[allow(unreachable_patterns)]
            _ => (),
        }
    }

    pub fn runtime_event(&mut self, event: RuntimeEvent) {
        match event {
            RuntimeEvent::Step {
                context,
                opcode,
                position,
                stack,
                memory,
            } => {
                // Create a context if needed.
                if self.new_context {
                    self.new_context = false;

                    self.context_stack.push(Context {
                        storage_cache: BTreeMap::new(),
                        address: context.address,
                        current_step: None,
                        global_storage_changes: BTreeMap::new(),
                    });
                }

                let depth = self.context_stack.len();

                // Ignore steps outside of any context (shouldn't even be possible).
                if let Some(context) = self.context_stack.last_mut() {
                    context.current_step = Some(Step {
                        opcode,
                        depth,
                        gas: 0,      // 0 for now, will add with gas events
                        gas_cost: 0, // 0 for now, will add with gas events
                        position: *position.as_ref().unwrap_or(&0) as usize,
                        memory: if self.disable_memory {
                            None
                        } else {
                            let memory = memory.expect("memory data to not be filtered out");

                            self.remaining_memory_usage = self
                                .remaining_memory_usage
                                .and_then(|inner| inner.checked_sub(memory.data.len()));

                            if self.remaining_memory_usage.is_none() {
                                return;
                            }

                            Some(memory.data.clone())
                        },
                        stack: if self.disable_stack {
                            None
                        } else {
                            let stack = stack.expect("stack data to not be filtered out");

                            self.remaining_memory_usage = self
                                .remaining_memory_usage
                                .and_then(|inner| inner.checked_sub(stack.data.len()));

                            if self.remaining_memory_usage.is_none() {
                                return;
                            }

                            Some(stack.data.clone())
                        },
                    });
                }
            }
            RuntimeEvent::StepResult {
                result,
                return_value,
            } => {
                // StepResult is expected to be emited after a step (in a context).
                // Only case StepResult will occur without a Step before is in a transfer
                // transaction to a non-contract address. However it will not contain any
                // steps and return an empty trace, so we can ignore this edge case.
                if let Some(context) = self.context_stack.last_mut() {
                    if let Some(current_step) = context.current_step.take() {
                        let Step {
                            opcode,
                            depth,
                            gas,
                            gas_cost,
                            position,
                            memory,
                            stack,
                        } = current_step;

                        let memory = memory.map(convert_memory);

                        let storage = if self.disable_storage {
                            None
                        } else {
                            self.remaining_memory_usage =
                                self.remaining_memory_usage.and_then(|inner| {
                                    inner.checked_sub(context.storage_cache.len() * 64)
                                });

                            if self.remaining_memory_usage.is_none() {
                                return;
                            }

                            Some(context.storage_cache.clone())
                        };

                        self.struct_logs.push(RawStepLog {
                            depth: depth.into(),
                            gas: gas.into(),
                            gas_cost: gas_cost.into(),
                            memory,
                            op: opcode,
                            pc: position.into(),
                            stack,
                            storage,
                        });
                    }
                }

                // We match on the capture to handle traps/exits.
                match result {
                    Err(Capture::Exit(reason)) => {
                        // Exit = we exit the context (should always be some)
                        if let Some(mut context) = self.context_stack.pop() {
                            // If final context is exited, we store gas and return value.
                            if self.context_stack.is_empty() {
                                self.return_value = return_value.to_vec();
                            }

                            // If the context exited without revert we must keep track of the
                            // updated storage keys.
                            if !self.disable_storage && matches!(reason, ExitReason::Succeed(_)) {
                                if let Some(parent_context) = self.context_stack.last_mut() {
                                    // Add cache to storage changes.
                                    context
                                        .global_storage_changes
                                        .insert(context.address, context.storage_cache);

                                    // Apply storage changes to parent, either updating its cache or map of changes.
                                    for (address, mut storage) in
                                        context.global_storage_changes.into_iter()
                                    {
                                        // Same address => We update its cache (only tracked keys)
                                        if parent_context.address == address {
                                            for (cached_key, cached_value) in
                                                parent_context.storage_cache.iter_mut()
                                            {
                                                if let Some(value) = storage.remove(cached_key) {
                                                    *cached_value = value;
                                                }
                                            }
                                        }
                                        // Otherwise, update the storage changes.
                                        else {
                                            parent_context
                                                .global_storage_changes
                                                .entry(address)
                                                .or_insert_with(BTreeMap::new)
                                                .append(&mut storage);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    Err(Capture::Trap(opcode)) if ContextType::from(opcode.clone()).is_some() => {
                        self.new_context = true;
                    }
                    _ => (),
                }
            }
            RuntimeEvent::SLoad {
                address: _,
                index,
                value,
            }
            | RuntimeEvent::SStore {
                address: _,
                index,
                value,
            } => {
                if let Some(context) = self.context_stack.last_mut() {
                    if !self.disable_storage {
                        context.storage_cache.insert(index, value);
                    }
                }
            }
            // We ignore other kinds of message if any (new ones may be added in the future).
            #[allow(unreachable_patterns)]
            _ => (),
        }
    }
}

impl ListenerT for Listener {
    fn event(&mut self, event: Event) {
        if self.remaining_memory_usage.is_none() {
            return;
        }

        match event {
            Event::Gasometer(e) => self.gasometer_event(e),
            Event::Runtime(e) => self.runtime_event(e),
            _ => {}
        };
    }

    fn step_event_filter(&self) -> StepEventFilter {
        StepEventFilter {
            enable_memory: !self.disable_memory,
            enable_stack: !self.disable_stack,
        }
    }
}

#[cfg(test)]
mod tests {
    use ethereum_types::U256;

    use evm::ExitRevert;

    use super::*;
    use crate::trace::tracing::{
        gasometer::Snapshot,
        runtime::{ExitSucceed, Memory, Stack},
        Context as RuntimeContext,
    };

    fn make_ctx(addr: u64) -> RuntimeContext {
        RuntimeContext {
            address: H160::from_low_u64_be(addr),
            caller: H160::from_low_u64_be(0x100),
            apparent_value: U256::zero(),
        }
    }

    fn make_snapshot(gas_limit: u64, used_gas: u64) -> Snapshot {
        Snapshot {
            gas_limit,
            memory_gas: 0,
            used_gas,
            refunded_gas: 0,
        }
    }

    #[test]
    fn test_raw_listener_nested_calls_storage_merge_and_revert() {
        let mut listener = Listener::new(false, false, false, 10_000);
        let filter = listener.step_event_filter();
        assert!(filter.enable_memory);
        assert!(filter.enable_stack);

        // Start transaction -> sets new_context = true
        listener.event(Event::Gasometer(GasometerEvent::RecordTransaction {
            cost: 21_000,
            snapshot: make_snapshot(100_000, 21_000),
        }));
        assert_eq!(listener.final_gas, 21_000);

        let slot_a = H256::from_low_u64_be(1);
        let slot_b = H256::from_low_u64_be(2);
        let val_1 = H256::from_low_u64_be(10);
        let val_2 = H256::from_low_u64_be(20);
        let val_3 = H256::from_low_u64_be(30);

        // Parent step 0 at address 1
        listener.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"SLOAD".to_vec(),
            position: Ok(0),
            stack: Some(Stack {
                data: vec![slot_a],
                limit: 1024,
            }),
            memory: Some(Memory {
                data: vec![0x01, 0x02],
                effective_len: U256::from(2),
                limit: 1024,
            }),
        }));
        listener.event(Event::Gasometer(GasometerEvent::RecordCost {
            cost: 100,
            snapshot: make_snapshot(100_000, 21_100),
        }));
        listener.event(Event::Runtime(RuntimeEvent::SLoad {
            address: H160::from_low_u64_be(1),
            index: slot_a,
            value: val_1,
        }));
        listener.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Ok(()),
            return_value: vec![],
        }));

        // Parent traps into CALL -> sets new_context = true
        listener.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"CALL".to_vec(),
            position: Ok(1),
            stack: Some(Stack {
                data: vec![],
                limit: 1024,
            }),
            memory: Some(Memory {
                data: vec![],
                effective_len: U256::zero(),
                limit: 1024,
            }),
        }));
        listener.event(Event::Gasometer(GasometerEvent::RecordDynamicCost {
            gas_cost: 700,
            memory_gas: 0,
            gas_refund: 0,
            snapshot: make_snapshot(100_000, 21_800),
        }));
        listener.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Err(Capture::Trap(b"CALL".to_vec())),
            return_value: vec![],
        }));

        // Child context at same address 1 updates slot_a and succeeds -> merges into parent cache
        listener.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"SSTORE".to_vec(),
            position: Ok(0),
            stack: Some(Stack {
                data: vec![],
                limit: 1024,
            }),
            memory: Some(Memory {
                data: vec![],
                effective_len: U256::zero(),
                limit: 1024,
            }),
        }));
        listener.event(Event::Runtime(RuntimeEvent::SStore {
            address: H160::from_low_u64_be(1),
            index: slot_a,
            value: val_2,
        }));
        listener.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Err(Capture::Exit(ExitReason::Succeed(ExitSucceed::Returned))),
            return_value: vec![0xAA],
        }));

        // Trap into another CALL at different address 2 -> succeeds -> stored in parent global_storage_changes
        listener.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"CALL".to_vec(),
            position: Ok(2),
            stack: Some(Stack {
                data: vec![],
                limit: 1024,
            }),
            memory: Some(Memory {
                data: vec![],
                effective_len: U256::zero(),
                limit: 1024,
            }),
        }));
        listener.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Err(Capture::Trap(b"CALL".to_vec())),
            return_value: vec![],
        }));
        listener.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(2),
            opcode: b"SSTORE".to_vec(),
            position: Ok(0),
            stack: Some(Stack {
                data: vec![],
                limit: 1024,
            }),
            memory: Some(Memory {
                data: vec![],
                effective_len: U256::zero(),
                limit: 1024,
            }),
        }));
        listener.event(Event::Runtime(RuntimeEvent::SStore {
            address: H160::from_low_u64_be(2),
            index: slot_b,
            value: val_3,
        }));
        listener.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Err(Capture::Exit(ExitReason::Succeed(ExitSucceed::Stopped))),
            return_value: vec![],
        }));

        // Trap into a reverting CALL -> storage change discarded
        listener.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"CALL".to_vec(),
            position: Ok(3),
            stack: Some(Stack {
                data: vec![],
                limit: 1024,
            }),
            memory: Some(Memory {
                data: vec![],
                effective_len: U256::zero(),
                limit: 1024,
            }),
        }));
        listener.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Err(Capture::Trap(b"CALL".to_vec())),
            return_value: vec![],
        }));
        listener.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"REVERT".to_vec(),
            position: Ok(0),
            stack: Some(Stack {
                data: vec![],
                limit: 1024,
            }),
            memory: Some(Memory {
                data: vec![],
                effective_len: U256::zero(),
                limit: 1024,
            }),
        }));
        listener.event(Event::Runtime(RuntimeEvent::SStore {
            address: H160::from_low_u64_be(1),
            index: slot_a,
            value: val_3,
        }));
        listener.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Err(Capture::Exit(ExitReason::Revert(ExitRevert::Reverted))),
            return_value: vec![],
        }));

        // Final parent step & exit
        listener.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"RETURN".to_vec(),
            position: Ok(4),
            stack: Some(Stack {
                data: vec![],
                limit: 1024,
            }),
            memory: Some(Memory {
                data: vec![],
                effective_len: U256::zero(),
                limit: 1024,
            }),
        }));
        listener.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Err(Capture::Exit(ExitReason::Succeed(ExitSucceed::Returned))),
            return_value: vec![0xDE, 0xAD],
        }));

        listener.finish_transaction(true, 22_000);
        assert!(listener.exec_flag);
        assert_eq!(listener.final_gas, 22_000);
        assert_eq!(listener.return_value, vec![0xDE, 0xAD]);
        assert!(!listener.struct_logs.is_empty());
        // Last parent step saw slot_a == val_2 (merged from succeeding child, unaffected by reverting child)
        let last_storage = listener
            .struct_logs
            .last()
            .unwrap()
            .storage
            .as_ref()
            .unwrap();
        assert_eq!(last_storage.get(&slot_a), Some(&val_2));
    }

    #[test]
    fn test_raw_listener_disabled_flags_and_memory_limits() {
        // All disabled
        let mut disabled = Listener::new(true, true, true, 0);
        let filter = disabled.step_event_filter();
        assert!(!filter.enable_memory);
        assert!(!filter.enable_stack);
        disabled.event(Event::Gasometer(GasometerEvent::RecordTransaction {
            cost: 21_000,
            snapshot: make_snapshot(50_000, 21_000),
        }));
        disabled.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"STOP".to_vec(),
            position: Ok(0),
            stack: None,
            memory: None,
        }));
        disabled.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Err(Capture::Exit(ExitReason::Succeed(ExitSucceed::Stopped))),
            return_value: vec![],
        }));
        assert_eq!(disabled.struct_logs.len(), 1);
        assert!(disabled.struct_logs[0].memory.is_none());
        assert!(disabled.struct_logs[0].stack.is_none());
        assert!(disabled.struct_logs[0].storage.is_none());

        // Memory budget exceeded on memory capture
        let mut mem_oom = Listener::new(true, false, true, 1);
        mem_oom.event(Event::Gasometer(GasometerEvent::RecordTransaction {
            cost: 0,
            snapshot: make_snapshot(50_000, 0),
        }));
        mem_oom.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"PUSH1".to_vec(),
            position: Ok(0),
            stack: None,
            memory: Some(Memory {
                data: vec![0u8; 4],
                effective_len: U256::from(4),
                limit: 1024,
            }),
        }));
        assert!(mem_oom.remaining_memory_usage.is_none());
        // Subsequent events are ignored once remaining_memory_usage is None
        mem_oom.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Ok(()),
            return_value: vec![],
        }));
        assert!(mem_oom.struct_logs.is_empty());

        // Memory budget exceeded on stack capture
        let mut stack_oom = Listener::new(true, true, false, 1);
        stack_oom.event(Event::Gasometer(GasometerEvent::RecordTransaction {
            cost: 0,
            snapshot: make_snapshot(50_000, 0),
        }));
        stack_oom.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"PUSH1".to_vec(),
            position: Ok(0),
            stack: Some(Stack {
                data: vec![H256::zero(), H256::zero()],
                limit: 1024,
            }),
            memory: None,
        }));
        assert!(stack_oom.remaining_memory_usage.is_none());

        // Memory budget exceeded on storage snapshot
        let mut storage_oom = Listener::new(false, true, true, 32);
        storage_oom.event(Event::Gasometer(GasometerEvent::RecordTransaction {
            cost: 0,
            snapshot: make_snapshot(50_000, 0),
        }));
        storage_oom.event(Event::Runtime(RuntimeEvent::Step {
            context: make_ctx(1),
            opcode: b"SSTORE".to_vec(),
            position: Ok(0),
            stack: None,
            memory: None,
        }));
        storage_oom.event(Event::Runtime(RuntimeEvent::SStore {
            address: H160::from_low_u64_be(1),
            index: H256::zero(),
            value: H256::from_low_u64_be(1),
        }));
        storage_oom.event(Event::Runtime(RuntimeEvent::StepResult {
            result: Ok(()),
            return_value: vec![],
        }));
        assert!(storage_oom.remaining_memory_usage.is_none());
        assert!(storage_oom.struct_logs.is_empty());
    }
}
