#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Prepare an isolated Rust workspace copy from a read-only NativeMetal src tree.

Never mutates the source tree. Applies the clean kernel GPU Hang Recovery fix:
1. backend-xnu-adreno (`poll_status` & `submit_ibs_internal`):
   When kernel GPU Hang Recovery succeeds (`FLAG_POISONED == 0` and the RO shared status
   page `recovery_epoch` advances), the kernel preserves every client's SMMU page tables
   and live BO GPU VA mappings even if `gCp.faults` also incremented due to another
   process's SMMU CB0 fault. Track `last_recovery_epoch: Option<u32>` (anchored without
   granting phantom allowance when `init_snap == None`) and a bounded single-slot
   `pending_split_recovery_fault: Option<Instant>` (<= 1 fault, <= 50 ms, cleared on any
   healthy poll, submission, fault, poisoned/unreadable `snap_after`, or epoch wrap) so
   clean recoveries synchronize `last_faults`/`last_suspends`/cached status-page epochs
   and purge transient PM4 ring/IB pools WITHOUT bumping `address_space_generation` or
   returning fatal `GpuFault` (which otherwise locked WindowServer permanently into
   `ResourceError::StaleGeneration { expected: 2, got: 1 }`). True poisoned/unrecovered
   faults (`FLAG_POISONED != 0`, `snap_after == None`, or `fault_delta > max_absorbable`)
   strictly bump `address_space_generation` and return `Err(GpuFault)`.
2. backend-xnu-adreno (`transport.rs` test helpers + 4-scenario + 3 adversarial unit tests)
   and `native-metal-v2-ffi` host-mock `sync_registry_generation` parity + integration test.
"""

from __future__ import annotations

import argparse
from pathlib import Path


def replace_once(source: str, marker: str, replacement: str, label: str) -> str:
    count = source.count(marker)
    if count != 1:
        raise ValueError(f"{label}: expected 1 match for {marker[:80]!r}, found {count}")
    return source.replace(marker, replacement, 1)


def sync_tree(src_root: Path, dst_root: Path) -> None:
    """Copy Rust workspace sources into dst_root, preserving mtime when unchanged."""
    dst_root.mkdir(parents=True, exist_ok=True)
    # Copy top-level Cargo manifest / lockfile
    for fname in ("Cargo.toml", "Cargo.lock"):
        sp = src_root / fname
        if sp.is_file():
            dp = dst_root / fname
            data = sp.read_bytes()
            if not dp.is_file() or dp.read_bytes() != data:
                dp.write_bytes(data)

    for rel_dir in (".cargo", "schema", "rust"):
        sdir = src_root / rel_dir
        if not sdir.is_dir():
            if rel_dir == ".cargo":
                continue
            raise FileNotFoundError(f"missing required directory: {sdir}")
        for sp in sdir.rglob("*"):
            rel = sp.relative_to(src_root)
            # Skip any stray target dirs inside src_root
            if "target" in rel.parts:
                continue
            dp = dst_root / rel
            if sp.is_dir():
                dp.mkdir(parents=True, exist_ok=True)
            elif sp.is_file():
                dp.parent.mkdir(parents=True, exist_ok=True)
                data = sp.read_bytes()
                if not dp.is_file() or dp.read_bytes() != data:
                    dp.write_bytes(data)


def patch_backend_xnu_adreno_lib(text: str) -> str:
    # 1. Add Option<u32> last_recovery_epoch and bounded single-slot split-poll window
    #    pending_split_recovery_fault to XnuAdrenoBackend.
    text = replace_once(
        text,
        """    cached_fault_epoch: u32,
    cached_suspends: u32,
    cached_recovery_epoch: u32,
    status_epoch_valid: bool,
}""",
        """    cached_fault_epoch: u32,
    cached_suspends: u32,
    cached_recovery_epoch: u32,
    last_recovery_epoch: Option<u32>,
    pending_split_recovery_fault: Option<Instant>,
    status_epoch_valid: bool,
}""",
        "backend-xnu-adreno fields",
    )

    # 2. Initialize new fields in XnuAdrenoBackend::new().
    #    If init_snap is None (seqlock contention during init), keep last_recovery_epoch = None
    #    so the first valid snap_after only anchors the baseline without granting allowance.
    text = replace_once(
        text,
        """            cached_fault_epoch,
            cached_suspends,
            cached_recovery_epoch,
            status_epoch_valid,
        })""",
        """            cached_fault_epoch,
            cached_suspends,
            cached_recovery_epoch,
            last_recovery_epoch: init_snap.map(|s| s.recovery_epoch),
            pending_split_recovery_fault: None,
            status_epoch_valid,
        })""",
        "backend-xnu-adreno new() init",
    )

    # 3. Fix poll_status() so successful non-poisoned kernel GPU Hang Recovery
    #    (`FLAG_POISONED == 0` with `recovery_epoch` advancing) never bumps
    #    `address_space_generation` or bricks innocent clients with `StaleGeneration`,
    #    while strictly preventing allowance banking across healthy polls/submits/timeouts,
    #    phantom allowance on init_snap == None, wrap-around abuse, and stale snap_before fallback.
    old_poll = """    pub fn poll_status(&mut self) -> Result<NativeAdrenoAbiStatus, XnuAdrenoError> {
        // M4.9 R2-1: Capture RO status-page snapshot BEFORE any GET_STATUS call.
        // If fault_epoch and suspends are unchanged and page is not poisoned, return in 0 traps.
        let snap_before = self.status_page.and_then(|p| Self::read_shared_status_raw(p.0));
        if self.status_epoch_valid {
            if let Some(s) = snap_before {
                if (s.flags & status_page::FLAG_POISONED) == 0
                    && s.fault_epoch == self.cached_fault_epoch
                    && s.suspends == self.cached_suspends
                    && s.recovery_epoch == self.cached_recovery_epoch
                {
                    self.status_page_poll_hits += 1;
                    return Ok(NativeAdrenoAbiStatus {
                        faults: self.last_faults,
                        suspends: self.last_suspends,
                    });
                }
            }
        }
        let mut st = NativeAdrenoAbiStatus::default();
        self.transport
            .call_tunnel(method::GET_STATUS, &[], as_bytes_mut(&mut st))?;
        if let Some(s) = snap_before {
            if (s.flags & status_page::FLAG_POISONED) == 0 {
                self.cached_fault_epoch = s.fault_epoch;
                self.cached_suspends = s.suspends;
                self.cached_recovery_epoch = s.recovery_epoch;
                self.status_epoch_valid = true;
            }
        }
        if st.faults != self.last_faults {
            let before = self.last_faults;
            self.last_faults = st.faults;
            self.last_suspends = st.suspends;
            self.address_space_generation += 1;
            self.purge_pm4_ring(true);
            self.purge_ib_pool();
            return Err(XnuAdrenoError::GpuFault {
                faults_before: before,
                faults_after: st.faults,
            });
        }
        if st.suspends != self.last_suspends {
            // NativeAdrenoPublish.cpp:369-382 increments `g.status.suspends` on a SUCCESSFUL
            // recoverable GPU restart ("after a restart every client goes on, as Metal's do")
            // while preserving every innocent client's SMMU address space and BO mappings.
            // Do NOT bump `address_space_generation` or return a fatal context-loss error here,
            // otherwise an unrelated app's recovered hang permanently bricks WindowServer with
            // StaleGeneration on every subsequent allocation.
            self.last_suspends = st.suspends;
            self.purge_pm4_ring(false);
            self.purge_ib_pool();
        }
        Ok(st)
    }"""

    new_poll = """    pub fn poll_status(&mut self) -> Result<NativeAdrenoAbiStatus, XnuAdrenoError> {
        // Bounded window for the microsecond kernel split-poll race (Scenario B), where the
        // kernel publishes `recovery_epoch++` before incrementing `gCp.faults++` under `gCp.lock`.
        const SPLIT_RECOVERY_FAULT_WINDOW: Duration = Duration::from_millis(50);

        // M4.9 R2-1: Capture RO status-page snapshot BEFORE any GET_STATUS call.
        // If fault_epoch, suspends, and recovery_epoch are unchanged and page is not poisoned,
        // return in 0 traps.
        let snap_before = self.status_page.and_then(|p| Self::read_shared_status_raw(p.0));
        if self.status_epoch_valid {
            if let Some(s) = snap_before {
                if (s.flags & status_page::FLAG_POISONED) == 0
                    && s.fault_epoch == self.cached_fault_epoch
                    && s.suspends == self.cached_suspends
                    && s.recovery_epoch == self.cached_recovery_epoch
                {
                    // Healthy poll with no new fault: close any prior split-poll window so
                    // non-SMMU clean recoveries never bank allowance for future unrelated faults.
                    self.pending_split_recovery_fault = None;
                    self.status_page_poll_hits += 1;
                    return Ok(NativeAdrenoAbiStatus {
                        faults: self.last_faults,
                        suspends: self.last_suspends,
                    });
                }
            }
        }
        let mut st = NativeAdrenoAbiStatus::default();
        self.transport
            .call_tunnel(method::GET_STATUS, &[], as_bytes_mut(&mut st))?;
        // Only trust `snap_after` (never fall back to stale `snap_before` to prove `!poisoned`).
        let snap_after = self.status_page.and_then(|p| Self::read_shared_status_raw(p.0));
        let now = Instant::now();
        let mut split_allowance: u32 = match self.pending_split_recovery_fault {
            Some(ts) if now.saturating_duration_since(ts) <= SPLIT_RECOVERY_FAULT_WINDOW => 1,
            _ => {
                self.pending_split_recovery_fault = None;
                0
            }
        };
        let (has_fresh_unpoisoned_snap, rec_delta) = match snap_after {
            Some(s) if (s.flags & status_page::FLAG_POISONED) == 0 => {
                let delta = match self.last_recovery_epoch {
                    None => {
                        // First valid observation after `init_snap == None`: anchor baseline only,
                        // never grant phantom recovery allowance.
                        self.last_recovery_epoch = Some(s.recovery_epoch);
                        0
                    }
                    Some(prev) => {
                        let raw = s.recovery_epoch.wrapping_sub(prev);
                        if raw > 0 && raw < 0x8000_0000 {
                            self.last_recovery_epoch = Some(s.recovery_epoch);
                            raw
                        } else {
                            if raw != 0 {
                                // Backward/wrap anomaly: re-anchor conservatively and drop allowance.
                                self.last_recovery_epoch = Some(s.recovery_epoch);
                                self.pending_split_recovery_fault = None;
                                split_allowance = 0;
                            }
                            0
                        }
                    }
                };
                (true, delta)
            }
            _ => {
                // Either `FLAG_POISONED != 0` or `snap_after == None` (unreadable / odd seqlock):
                // conservatively invalidate status cache and forbid absorbing any fault delta.
                self.pending_split_recovery_fault = None;
                self.status_epoch_valid = false;
                split_allowance = 0;
                (false, 0)
            }
        };
        // Only cache the RO status-page epochs when `snap_after` is non-poisoned and consistent
        // with GET_STATUS, so a concurrent fault after GET_STATUS is never masked on 0-trap polls.
        if let Some(s) = snap_after {
            if (s.flags & status_page::FLAG_POISONED) == 0
                && s.fault_epoch == st.faults as u32
                && s.suspends == st.suspends as u32
            {
                self.cached_fault_epoch = s.fault_epoch;
                self.cached_suspends = s.suspends;
                self.cached_recovery_epoch = s.recovery_epoch;
                self.status_epoch_valid = true;
            } else {
                self.status_epoch_valid = false;
            }
        }
        if st.faults != self.last_faults {
            let before = self.last_faults;
            let fault_delta = st.faults.saturating_sub(before);
            // Any fault observation consumes/closes the split-poll window.
            self.pending_split_recovery_fault = None;
            let max_absorbable = u64::from(rec_delta).saturating_add(u64::from(split_allowance));
            if has_fresh_unpoisoned_snap && fault_delta > 0 && fault_delta <= max_absorbable {
                // X1E kernel GPU Hang Recovery succeeded (`FLAG_POISONED == 0` and
                // `recovery_epoch` advanced): the kernel halted GBIF, cleared the CB0 fault,
                // flushed TLB, and re-initialized CP/Ring while preserving every client's
                // SMMU page tables and live BO GPU VA mappings. Even when global `gCp.faults`
                // also incremented due to another process's SMMU fault, do NOT bump
                // `address_space_generation` or return fatal `GpuFault`, otherwise innocent
                // clients (notably WindowServer) get permanently locked out with
                // `ResourceError::StaleGeneration` on every pre-existing resident texture.
                self.last_faults = st.faults;
                self.last_suspends = st.suspends;
                self.purge_pm4_ring(false);
                self.purge_ib_pool();
                return Ok(st);
            }
            self.last_faults = st.faults;
            self.last_suspends = st.suspends;
            self.address_space_generation += 1;
            self.purge_pm4_ring(true);
            self.purge_ib_pool();
            return Err(XnuAdrenoError::GpuFault {
                faults_before: before,
                faults_after: st.faults,
            });
        }
        if has_fresh_unpoisoned_snap && rec_delta > 0 {
            // Arm single-slot bounded split-poll window (capped at 1, never accumulated).
            self.pending_split_recovery_fault = Some(now);
        } else {
            // Healthy poll with no recovery_epoch advance and no fault: clear any prior window.
            self.pending_split_recovery_fault = None;
        }
        if st.suspends != self.last_suspends || rec_delta > 0 {
            // NativeAdrenoPublish.cpp:369-382 increments `g.status.suspends` on a SUCCESSFUL
            // recoverable GPU restart ("after a restart every client goes on, as Metal's do")
            // while preserving every innocent client's SMMU address space and BO mappings.
            // Do NOT bump `address_space_generation` or return a fatal context-loss error here,
            // otherwise an unrelated app's recovered hang permanently bricks WindowServer with
            // StaleGeneration on every subsequent allocation.
            self.last_suspends = st.suspends;
            self.purge_pm4_ring(false);
            self.purge_ib_pool();
        }
        Ok(st)
    }"""

    text = replace_once(text, old_poll, new_poll, "backend-xnu-adreno poll_status")

    # 3b. Clear any pending split-poll window whenever a new submission proceeds on the GPU.
    text = replace_once(
        text,
        """        // G4-1: Proactively recycle GPU-completed IB BOs via the 0-trap shared status page
        // BEFORE popping from the IB pool so rapid async submits hit warm pool buckets!
        self.retire_completed_ibs_from_status_page();""",
        """        // A new submission ends any prior split-poll recovery window so non-SMMU clean
        // recoveries never bank allowance across later unrelated submissions.
        self.pending_split_recovery_fault = None;

        // G4-1: Proactively recycle GPU-completed IB BOs via the 0-trap shared status page
        // BEFORE popping from the IB pool so rapid async submits hit warm pool buckets!
        self.retire_completed_ibs_from_status_page();""",
        "backend-xnu-adreno submit_ibs_internal clear split window",
    )

    # 4. Append comprehensive unit tests for GPU Hang Recovery + 3 adversarial regression tests.
    test_marker = """    #[test]
    fn xnu_backend_r21_status_page_zero_trap_and_fault_fallback() {"""
    extra_tests = """    #[test]
    fn x1e_clean_gpu_hang_recovery_preserves_generation_and_poisoned_still_rejects() {
        let mut tr = MockXnuTransport::default();
        tr.params_flags |= params_flags::STATUS_PAGE
            | params_flags::SUBMIT_MANIFEST
            | params_flags::SUBMIT_MANIFEST_SEED;
        tr.auto_retire_status_page = false;
        let mut backend = XnuAdrenoBackend::new(tr, 1).unwrap();
        assert_eq!(backend.address_space_generation(), 1);

        // Allocate a resident BO (models WindowServer's persistent IOSurface / texture).
        let req = ResourceAllocRequest {
            kind: ResourceKind::Texture2D as u16,
            size_bytes: 4096,
            align_bytes: 4096,
            pixel_format: PixelFormat::Bgra8Unorm as u16,
            layout: ImageLayout::Linear as u16,
            width: 32,
            height: 32,
            stride_bytes: 128,
            visibility: NmVisibilityContract {
                coherency_mode: CoherencyMode::OwnedCoherent as u32,
                cpu_access_mask: 3,
                gpu_access_mask: map_perm::READ | map_perm::WRITE,
                capability_flags: 0,
            },
            external_handle: None,
        };
        let ws_bo = backend.allocate_or_import(&req).unwrap();
        assert_eq!(ws_bo.gpu_addr.address_space_generation, 1);

        // Submit fence 1 before another app crashes and triggers GPU Hang Recovery.
        let ib = [0x7010_0001u32, 0u32];
        let f1 = backend.submit_ibs(&[&ib], None, 5_000_000_000).unwrap();

        // Scenario A (Order 1 - simultaneous recovery + fault):
        // Another app triggers SMMU CB0 fault -> kernel recoverHungGpuLocked() succeeds:
        // suspends 0->1, recovery_epoch 0->1, faults 0->1, FLAG_POISONED == 0.
        backend.transport_mut().faults = 1;
        backend.transport_mut().suspends = 1;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE,
            1,
            1,
            [1, 0],
            1,
            1,
            1,
        );
        let st1 = backend.poll_status().expect("clean GPU Hang Recovery must not brick client");
        assert_eq!(st1.faults, 1);
        assert_eq!(st1.suspends, 1);
        assert_eq!(backend.address_space_generation(), 1, "live BO mappings survive clean recovery");
        assert!(backend.bo_descriptor(ws_bo.token).is_some());
        assert!(backend.map_gpu_va(ws_bo.token).is_ok());
        assert!(backend.retire(f1).is_ok());

        // Subsequent poll hits 0-trap fast path again.
        let calls_before = backend.transport().get_status_calls;
        let st1_fast = backend.poll_status().unwrap();
        assert_eq!(st1_fast.faults, 1);
        assert_eq!(backend.transport().get_status_calls, calls_before);

        // Submit fence 2 on the recovered GPU referencing the same generation-1 BO.
        let f2 = backend.submit_ibs(&[&ib], None, 5_000_000_000).unwrap();
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE,
            2,
            2,
            [2, 0],
            1,
            1,
            1,
        );
        assert_eq!(backend.wait(f2, 5_000_000_000).unwrap(), true);
        assert!(backend.retire(f2).is_ok());

        // Scenario B (Order 2 - split-poll race):
        // Kernel publishes recovery_epoch 1->2 & suspends 1->2 first, client polls, then
        // kernel increments faults 1->2 immediately after with FLAG_POISONED == 0.
        backend.transport_mut().suspends = 2;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE,
            2,
            2,
            [2, 0],
            1,
            2,
            2,
        );
        let st2a = backend.poll_status().expect("recovery_epoch advance without fault yet");
        assert_eq!(st2a.suspends, 2);
        assert_eq!(backend.address_space_generation(), 1);

        backend.transport_mut().faults = 2;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE,
            2,
            2,
            [2, 0],
            2,
            2,
            2,
        );
        let st2b = backend.poll_status().expect("paired CB0 fault after recovery must not bump gen");
        assert_eq!(st2b.faults, 2);
        assert_eq!(backend.address_space_generation(), 1);
        assert!(backend.map_gpu_va(ws_bo.token).is_ok());

        // Scenario C: True failed recovery (`FLAG_POISONED != 0`, `recovery_epoch` unchanged)
        // MUST bump address_space_generation and reject stale BOs.
        backend.transport_mut().faults = 3;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_POISONED,
            2,
            2,
            [2, 0],
            3,
            2,
            2,
        );
        assert!(matches!(
            backend.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 2, faults_after: 3 })
        ));
        assert_eq!(backend.address_space_generation(), 2);
        assert!(backend.map_gpu_va(ws_bo.token).is_err());
        assert!(backend.bo_descriptor(ws_bo.token).is_none());

        // Scenario D: Unrecovered fault without recovery_epoch advance (even if not poisoned)
        // MUST still bump address_space_generation.
        backend.transport_mut().faults = 4;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE,
            2,
            2,
            [2, 0],
            4,
            2,
            2,
        );
        assert!(matches!(
            backend.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 3, faults_after: 4 })
        ));
        assert_eq!(backend.address_space_generation(), 3);
        backend.free_bo(ws_bo.token).unwrap();
    }

    #[test]
    fn x1e_adv_a1_1_non_smmu_recovery_does_not_bank_allowance_or_swallow_unrecovered_fault() {
        let mut tr = MockXnuTransport::default();
        tr.params_flags |= params_flags::STATUS_PAGE
            | params_flags::SUBMIT_MANIFEST
            | params_flags::SUBMIT_MANIFEST_SEED;
        tr.auto_retire_status_page = false;
        let mut backend = XnuAdrenoBackend::new(tr, 1).unwrap();
        let ib = [0x7010_0001u32, 0u32];

        // E1: Non-SMMU clean recovery (recovery_epoch 0->1, faults 0->0) followed by a healthy
        // poll MUST clear the split-poll window so a later unrecovered fault bumps generation.
        backend.transport_mut().suspends = 1;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, 0, 0, [0, 0], 0, 1, 1,
        );
        assert!(backend.poll_status().is_ok());
        assert_eq!(backend.address_space_generation(), 1);
        // Next healthy poll (0-trap fast path) ends the split-poll window.
        assert!(backend.poll_status().is_ok());
        // Later unrecovered fault without recovery_epoch advance MUST fail and bump generation.
        backend.transport_mut().faults = 1;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, 0, 0, [0, 0], 1, 1, 1,
        );
        assert!(matches!(
            backend.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 0, faults_after: 1 })
        ));
        assert_eq!(backend.address_space_generation(), 2);

        // E2: Non-SMMU clean recovery followed by submit_ibs() MUST also clear the split window.
        backend.transport_mut().suspends = 2;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, 0, 0, [0, 0], 1, 2, 2,
        );
        assert!(backend.poll_status().is_ok());
        let f = backend.submit_ibs(&[&ib], None, 5_000_000_000).unwrap();
        backend.transport_mut().faults = 2;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, f.value as u32, f.value as u32, [f.value as u32, 0], 2, 2, 2,
        );
        assert!(matches!(
            backend.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 1, faults_after: 2 })
        ));
        assert_eq!(backend.address_space_generation(), 3);

        // E3: Non-SMMU clean recovery followed by >50 ms idle (zero intervening polls/submits)
        // MUST expire the split window so a later unrecovered fault bumps generation.
        backend.transport_mut().suspends = 3;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, f.value as u32, f.value as u32, [f.value as u32, 0], 2, 3, 3,
        );
        assert!(backend.poll_status().is_ok());
        std::thread::sleep(Duration::from_millis(60));
        backend.transport_mut().faults = 3;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, f.value as u32, f.value as u32, [f.value as u32, 0], 3, 3, 3,
        );
        assert!(matches!(
            backend.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 2, faults_after: 3 })
        ));
        assert_eq!(backend.address_space_generation(), 4);

        // E4: Multiple consecutive non-SMMU recoveries MUST NOT accumulate allowance > 1.
        backend.transport_mut().suspends = 4;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, f.value as u32, f.value as u32, [f.value as u32, 0], 3, 4, 4,
        );
        assert!(backend.poll_status().is_ok());
        backend.transport_mut().suspends = 5;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, f.value as u32, f.value as u32, [f.value as u32, 0], 3, 5, 5,
        );
        assert!(backend.poll_status().is_ok());
        backend.transport_mut().faults = 5; // delta=2 > cap=1
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, f.value as u32, f.value as u32, [f.value as u32, 0], 5, 5, 5,
        );
        assert!(matches!(
            backend.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 3, faults_after: 5 })
        ));
        assert_eq!(backend.address_space_generation(), 5);

        // E5: Backward recovery_epoch wrap (5 -> 2) MUST NOT grant wrap-around allowance.
        backend.transport_mut().faults = 6;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, f.value as u32, f.value as u32, [f.value as u32, 0], 6, 5, 2,
        );
        assert!(matches!(
            backend.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 5, faults_after: 6 })
        ));
        assert_eq!(backend.address_space_generation(), 6);
    }

    #[test]
    fn x1e_adv_a1_2_init_snap_none_does_not_grant_phantom_allowance() {
        // Case A: Client starts while status page has odd seqlock (init_snap == None) and
        // system already has recovery_epoch == 2, faults == 2. First healthy poll anchors
        // baseline without granting allowance; subsequent unrecovered fault MUST fail.
        let mut tr = MockXnuTransport::default();
        tr.params_flags |= params_flags::STATUS_PAGE
            | params_flags::SUBMIT_MANIFEST
            | params_flags::SUBMIT_MANIFEST_SEED;
        tr.auto_retire_status_page = false;
        tr.faults = 2;
        tr.suspends = 2;
        tr.status_page_box.fault_epoch = 2;
        tr.status_page_box.suspends = 2;
        tr.status_page_box.recovery_epoch = 2;
        tr.status_page_box.seq = 1; // Odd seq => read_shared_status_raw returns None during new()!

        let mut backend = XnuAdrenoBackend::new(tr, 1).unwrap();
        assert_eq!(backend.address_space_generation(), 1);
        // Status page completes write with unchanged recovery_epoch == 2.
        backend.transport_mut().status_page_box.seq = 2;
        assert!(backend.poll_status().is_ok());
        assert_eq!(backend.address_space_generation(), 1);

        // Unrecovered fault (faults 2->3, recovery_epoch still 2) MUST NOT be swallowed!
        backend.transport_mut().faults = 3;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, 0, 0, [0, 0], 3, 2, 2,
        );
        assert!(matches!(
            backend.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 2, faults_after: 3 })
        ));
        assert_eq!(backend.address_space_generation(), 2);

        // Case B: Unrecovered fault arrives BEFORE the first poll after init_snap == None.
        let mut tr2 = MockXnuTransport::default();
        tr2.params_flags |= params_flags::STATUS_PAGE;
        tr2.auto_retire_status_page = false;
        tr2.faults = 5;
        tr2.suspends = 5;
        tr2.status_page_box.fault_epoch = 5;
        tr2.status_page_box.suspends = 5;
        tr2.status_page_box.recovery_epoch = 5;
        tr2.status_page_box.seq = 1;
        let mut backend2 = XnuAdrenoBackend::new(tr2, 1).unwrap();
        backend2.transport_mut().faults = 6;
        backend2.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, 0, 0, [0, 0], 6, 5, 5,
        );
        assert!(matches!(
            backend2.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 5, faults_after: 6 })
        ));
        assert_eq!(backend2.address_space_generation(), 2);
    }

    #[test]
    fn x1e_adv_a1_3_snap_after_none_never_falls_back_to_stale_snap_before() {
        let mut tr = MockXnuTransport::default();
        tr.params_flags |= params_flags::STATUS_PAGE
            | params_flags::SUBMIT_MANIFEST
            | params_flags::SUBMIT_MANIFEST_SEED;
        tr.auto_retire_status_page = false;
        let mut backend = XnuAdrenoBackend::new(tr, 1).unwrap();

        // Arm the split-poll window via a clean recovery_epoch advance (faults still 0).
        backend.transport_mut().suspends = 1;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, 0, 0, [0, 0], 0, 1, 1,
        );
        assert!(backend.poll_status().is_ok());
        assert_eq!(backend.address_space_generation(), 1);

        // Now simulate a fault racing with kernel entering seqlock (odd seq) during GET_STATUS
        // to publish FLAG_POISONED: snap_before sees non-poisoned status page (fault_epoch=1 to
        // exit 0-trap fast path), then GET_STATUS makes snap_after return None.
        backend.transport_mut().faults = 1;
        backend.transport_mut().publish_mock_status_page_with_recovery(
            status_page::FLAG_IRQ_RETIRE, 0, 0, [0, 0], 1, 1, 1,
        );
        backend.transport_mut().fail_status_page_after_get_status = true;

        assert!(matches!(
            backend.poll_status(),
            Err(XnuAdrenoError::GpuFault { faults_before: 0, faults_after: 1 })
        ));
        assert_eq!(backend.address_space_generation(), 2);
        assert!(!backend.status_page_active());
    }

"""
    text = replace_once(text, test_marker, extra_tests + test_marker, "backend-xnu-adreno tests")
    return text


def patch_backend_xnu_adreno_transport(text: str) -> str:
    text = replace_once(
        text,
        """    pub status_page_box: Box<NativeAdrenoSharedStatus>,
    pub auto_retire_status_page: bool,
}""",
        """    pub status_page_box: Box<NativeAdrenoSharedStatus>,
    pub auto_retire_status_page: bool,
    pub fail_status_page_after_get_status: bool,
}""",
        "backend-xnu-adreno transport struct field",
    )
    text = replace_once(
        text,
        """            status_page_box: sp,
            auto_retire_status_page: true,
        }""",
        """            status_page_box: sp,
            auto_retire_status_page: true,
            fail_status_page_after_get_status: false,
        }""",
        "backend-xnu-adreno transport Default init",
    )
    text = replace_once(
        text,
        """            method::GET_STATUS => {
                self.get_status_calls += 1;
                let rep = NativeAdrenoAbiStatus {
                    faults: self.faults,
                    suspends: self.suspends,
                };""",
        """            method::GET_STATUS => {
                self.get_status_calls += 1;
                if self.fail_status_page_after_get_status {
                    self.fail_status_page_after_get_status = false;
                    self.status_page_box.seq |= 1;
                }
                let rep = NativeAdrenoAbiStatus {
                    faults: self.faults,
                    suspends: self.suspends,
                };""",
        "backend-xnu-adreno transport GET_STATUS odd-seq hook",
    )
    marker = """        self.status_page_box.fault_epoch = fault_epoch;
        self.status_page_box.suspends = suspends;
        self.status_page_box.seq = next_even;
    }
}"""
    replacement = """        self.status_page_box.fault_epoch = fault_epoch;
        self.status_page_box.suspends = suspends;
        self.status_page_box.seq = next_even;
    }

    pub fn publish_mock_status_page_with_recovery(
        &mut self,
        flags: u32,
        submitted: u32,
        global_retired: u32,
        ring_retired: [u32; 2],
        fault_epoch: u32,
        suspends: u32,
        recovery_epoch: u32,
    ) {
        let next_even = self.status_page_box.seq.wrapping_add(2);
        self.status_page_box.seq = next_even.wrapping_sub(1);
        self.status_page_box.flags = flags;
        self.status_page_box.submitted = submitted;
        self.status_page_box.global_retired = global_retired;
        self.status_page_box.ring_retired = ring_retired;
        self.status_page_box.fault_epoch = fault_epoch;
        self.status_page_box.suspends = suspends;
        self.status_page_box.recovery_epoch = recovery_epoch;
        self.status_page_box.seq = next_even;
    }
}"""
    return replace_once(text, marker, replacement, "backend-xnu-adreno transport helper")


def patch_ffi_tests(text: str) -> str:
    """Keep host-mock/test `nm_v2_wait_fence` GpuFault path in parity with macOS production
    (`g.sync_registry_generation()`), and add an end-to-end FFI test exercising
    `nm_v2_batch_commit` across GPU Hang Recovery vs true poisoned faults."""
    text = replace_once(
        text,
        """                Err(
                    backend_xnu_adreno::XnuAdrenoError::GpuFault { .. }
                    | backend_xnu_adreno::XnuAdrenoError::GpuSuspended { .. },
                ) => {
                    g.retire_completed_fences_up_to(fence_value, fence);
                    g.last_completed_fence = g.last_completed_fence.max(fence.value);
                    return NM_V2_ERR_FAULT;
                }""",
        """                Err(
                    backend_xnu_adreno::XnuAdrenoError::GpuFault { .. }
                    | backend_xnu_adreno::XnuAdrenoError::GpuSuspended { .. },
                ) => {
                    g.retire_completed_fences_up_to(fence_value, fence);
                    g.last_completed_fence = g.last_completed_fence.max(fence.value);
                    g.sync_registry_generation();
                    return NM_V2_ERR_FAULT;
                }""",
        "native-metal-v2-ffi host-mock sync_registry_generation",
    )
    marker = "    #[test]\n    fn ffi_fence_wait_and_fault_recovery_resets_registry() {"
    if marker not in text:
        tests_header = "#[cfg(test)]\nmod tests {\n    use super::*;\n"
        idx = text.find(tests_header)
        if idx == -1:
            raise ValueError("native-metal-v2-ffi/src/lib.rs: unable to locate #[cfg(test)] mod tests")
        insert_at = idx + len(tests_header)
    else:
        insert_at = text.index(marker)

    ffi_test = """    #[test]
    fn x1e_ffi_batch_commit_survives_clean_gpu_hang_recovery_without_stale_generation() {
        let mut dev: *mut NmV2Device = std::ptr::null_mut();
        assert_eq!(nm_v2_device_create(0, &mut dev), NM_V2_OK);
        assert!(!dev.is_null());

        // Enable RO status page on the mock device to mirror X1E recovery_epoch / FLAG_POISONED.
        unsafe {
            let d = &*dev;
            let mut g = d.inner.lock().unwrap();
            let mut tr = backend_xnu_adreno::transport::MockXnuTransport::default();
            tr.params_flags |= backend_xnu_adreno::abi::params_flags::STATUS_PAGE
                | backend_xnu_adreno::abi::params_flags::SUBMIT_MANIFEST
                | backend_xnu_adreno::abi::params_flags::SUBMIT_MANIFEST_SEED;
            tr.auto_retire_status_page = false;
            g.backend = backend_xnu_adreno::XnuAdrenoBackend::new(tr, 1).unwrap();
        }

        // Allocate a resident WindowServer-like buffer at address_space_generation = 1.
        let mut buf = NmV2ResourceInfo::default();
        assert_eq!(
            nm_v2_resource_alloc(dev, 1, 4096, 4096, 0, 4096, 1, 4096, 0, &mut buf),
            NM_V2_OK
        );

        let mut batch: *mut NmV2CommandBatch = std::ptr::null_mut();
        assert_eq!(nm_v2_batch_create(dev, &mut batch), NM_V2_OK);
        assert_eq!(
            nm_v2_batch_blit_fill_buffer(batch, buf.token_id, buf.token_generation, buf.token_kind, buf.token_flags, 0, 256, 0xAB),
            NM_V2_OK
        );
        let mut fence1: u64 = 0;
        assert_eq!(nm_v2_batch_commit(dev, batch, &mut fence1), NM_V2_OK);
        assert!(fence1 > 0);

        // Simulate another app crashing -> SMMU CB0 fault -> clean kernel GPU Hang Recovery
        // (`faults=1, suspends=1, recovery_epoch=1, FLAG_POISONED=0`).
        unsafe {
            let d = &*dev;
            let mut g = d.inner.lock().unwrap();
            g.backend.transport_mut().faults = 1;
            g.backend.transport_mut().suspends = 1;
            g.backend.transport_mut().publish_mock_status_page_with_recovery(
                backend_xnu_adreno::abi::status_page::FLAG_IRQ_RETIRE,
                fence1 as u32,
                fence1 as u32,
                [fence1 as u32, 0],
                1,
                1,
                1,
            );
        }
        assert_eq!(nm_v2_wait_fence(dev, fence1, 1_000_000_000), NM_V2_OK);

        // Pre-existing resident resource MUST still commit cleanly with zero StaleGeneration.
        assert_eq!(
            nm_v2_batch_blit_fill_buffer(batch, buf.token_id, buf.token_generation, buf.token_kind, buf.token_flags, 0, 256, 0xCD),
            NM_V2_OK
        );
        let mut fence2: u64 = 0;
        assert_eq!(nm_v2_batch_commit(dev, batch, &mut fence2), NM_V2_OK);
        assert!(fence2 > fence1);
        unsafe {
            let d = &*dev;
            let mut g = d.inner.lock().unwrap();
            g.backend.transport_mut().publish_mock_status_page_with_recovery(
                backend_xnu_adreno::abi::status_page::FLAG_IRQ_RETIRE,
                fence2 as u32,
                fence2 as u32,
                [fence2 as u32, 0],
                1,
                1,
                1,
            );
        }
        assert_eq!(nm_v2_wait_fence(dev, fence2, 1_000_000_000), NM_V2_OK);

        // Now simulate a FAILED recovery (`FLAG_POISONED != 0`, `faults=2`, `recovery_epoch` stuck at 1):
        // wait_fence MUST report NM_V2_ERR_FAULT, sync registry to gen 2, and reject gen-1 resource
        // with StaleGeneration (NM_V2_ERR_PLAN).
        assert_eq!(
            nm_v2_batch_blit_fill_buffer(batch, buf.token_id, buf.token_generation, buf.token_kind, buf.token_flags, 0, 256, 0xEF),
            NM_V2_OK
        );
        let mut fence3: u64 = 0;
        assert_eq!(nm_v2_batch_commit(dev, batch, &mut fence3), NM_V2_OK);
        unsafe {
            let d = &*dev;
            let mut g = d.inner.lock().unwrap();
            g.backend.transport_mut().faults = 2;
            g.backend.transport_mut().publish_mock_status_page_with_recovery(
                backend_xnu_adreno::abi::status_page::FLAG_POISONED,
                fence3 as u32,
                fence3 as u32,
                [fence3 as u32, 0],
                2,
                1,
                1,
            );
        }
        assert_eq!(nm_v2_wait_fence(dev, fence3, 1_000_000_000), NM_V2_ERR_FAULT);

        assert_eq!(
            nm_v2_batch_blit_fill_buffer(batch, buf.token_id, buf.token_generation, buf.token_kind, buf.token_flags, 0, 256, 0x11),
            NM_V2_OK
        );
        let mut fence4: u64 = 0;
        assert_eq!(nm_v2_batch_commit(dev, batch, &mut fence4), NM_V2_ERR_PLAN);
        let mut err_buf = [0i8; 256];
        let err_len = nm_v2_device_copy_last_error(dev, err_buf.as_mut_ptr(), err_buf.len() as u32);
        assert!(err_len > 0);
        let err_str = unsafe { std::ffi::CStr::from_ptr(err_buf.as_ptr()) }.to_str().unwrap();
        assert!(
            err_str.contains("StaleGeneration { expected: 2, got: 1 }"),
            "unexpected error string: {err_str}"
        );

        nm_v2_batch_destroy(batch);
        assert_eq!(
            nm_v2_resource_destroy(dev, buf.token_id, buf.token_generation, buf.token_kind, buf.token_flags),
            NM_V2_OK
        );
        nm_v2_device_destroy(dev);
    }

"""
    prefix = "\n" if marker not in text else ""
    return text[:insert_at] + prefix + ffi_test + text[insert_at:]


def prepare(src_root: Path, out_root: Path) -> None:
    if src_root.resolve() == out_root.resolve():
        raise ValueError("prepare-rust-sources.py requires a separate output directory")
    sync_tree(src_root, out_root)

    lib_path = out_root / "rust/backend-xnu-adreno/src/lib.rs"
    tr_path = out_root / "rust/backend-xnu-adreno/src/transport.rs"
    ffi_path = out_root / "rust/native-metal-v2-ffi/src/lib.rs"

    for path, fn in (
        (lib_path, patch_backend_xnu_adreno_lib),
        (tr_path, patch_backend_xnu_adreno_transport),
        (ffi_path, patch_ffi_tests),
    ):
        updated = fn(path.read_text(encoding="utf-8"))
        if path.read_text(encoding="utf-8") != updated:
            path.write_text(updated, encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("src_root", type=Path)
    parser.add_argument("out_root", type=Path)
    args = parser.parse_args()
    prepare(args.src_root, args.out_root)
