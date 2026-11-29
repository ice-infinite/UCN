//! Routed Origin mutual authentication over the separately configured control lane.
//! The product supplies trust and durable media, not a successor Session.

use super::{BackendMaintenance, NativeMaintenance, NativeRoutedBackend};
use crate::{
    DatagramOutcome, PeerTxDriver, RoutedCounterBank, RoutedOriginControl,
    RoutedOriginControlRoute, RoutedOriginHandoff,
};
use ucn_owner::{CallbackClaim, CallbackGate};
use ucn_persistence::{
    CodecWorkspace, DomainKey, DomainKind, PersistenceHandle, PersistenceOwner, PersistenceProof,
    PersistenceProvider, RequestState,
};
use ucn_security::{
    AccessRequest, AclRule, CryptoProvider, CurrentFacts, DurabilityBase, HandshakeCandidate,
    HandshakeProof, ORIGIN_REAUTH_RECORD_BYTES, ORIGIN_REAUTH_RECOVERY_MAX_LOGICAL_BYTES,
    ORIGIN_REAUTH_RECOVERY_RECORD_BYTES, ORIGIN_REAUTH_RECOVERY_SIGN_BYTES,
    ORIGIN_REAUTH_SIGN_BYTES, OriginReauthFragment, OriginReauthRecord,
    OriginReauthRecoveryEvidence, OriginReauthRecoveryPlan, OriginReauthRecoveryRecord,
    OriginReauthSessionPlan, PeerReauthProvider, SESSION_RECORD_BYTES, SecurityOwner,
    SessionHandle,
};
use ucn_types::{Error, HopProfile, Result};

mod cold;
pub use cold::*;

/// Immutable local policy for one fixed, product-approved independent Origin pair.
#[derive(Clone, Copy)]
pub struct RoutedOriginReauthConfig {
    /// Current exact Native predecessor; not merely an on-wire serial.
    pub predecessor: SessionHandle,
    /// Existing Foundation lane of that exact Origin pair.
    pub domain: DomainKey,
    /// Local role; must agree with the registered ordered pair.
    pub initiator: bool,
    /// Fresh nonzero initiator transaction ID (zero for the responder).
    pub transaction: u64,
    /// Fresh local nonce, provided once per independent transaction by the product.
    pub nonce: u64,
    /// Nonrenewing local handshake time budget.
    pub timeout_us: u64,
    /// Fixed agreed maximum Session duration.
    pub session_lifetime_us: u64,
    /// Minimum interval between whole-message sends.
    pub retry_us: u64,
    /// Fixed maximum admitted fragment jobs over this entire transaction.
    pub max_attempts: u16,
    /// Exact signature size from product policy, 16 through 64.
    pub proof_bytes: u8,
}

/// Drives one bounded maintenance visit from the normal product owner loop.
/// Using `NativeRoot::maintain` does not expose a successor to the caller for installation.
pub struct DriveRoutedOriginReauth<
    'a,
    'media,
    const D: usize,
    const Q: usize,
    const Z: usize,
    P,
    S,
    F,
> {
    /// Fixed transaction workspace, retained across every visit.
    pub state: &'a mut RoutedOriginReauth,
    /// Actual local Foundation with the old record, reused across the transition.
    pub persistence: &'a mut PersistenceOwner<'media, D, Q, Z>,
    /// Actual product media Provider.
    pub store: &'a mut P,
    /// Product-bound local identity signer and exact peer verification provider.
    pub signer: &'a mut S,
    /// Product issues the exact immutable ACL for the authenticated candidate.
    pub configure_acl: F,
}

#[derive(Clone, Copy, Eq, PartialEq)]
enum Phase {
    Idle,
    WaitChallenge,
    WaitResponse,
    Fence,
    Drain,
    Evidence,
    Persisting,
    WaitAccept,
    SendAccept,
    Install,
    Final,
    Failed,
}

struct Tx {
    bytes: [u8; ORIGIN_REAUTH_RECOVERY_MAX_LOGICAL_BYTES],
    stage: u8,
    len: usize,
    index: u8,
    due: u64,
    pending: bool,
    whole_sent: bool,
}
impl Tx {
    const EMPTY: Self = Self {
        bytes: [0; ORIGIN_REAUTH_RECOVERY_MAX_LOGICAL_BYTES],
        stage: 0,
        len: 0,
        index: 0,
        due: 0,
        pending: false,
        whole_sent: false,
    };
    fn fragment(&self, transaction: u64) -> Result<OriginReauthFragment<'_>> {
        let offset = usize::from(self.index) * 64;
        Ok(OriginReauthFragment {
            stage: self.stage,
            index: self.index,
            transaction,
            total_bytes: u16::try_from(self.len).map_err(|_| Error::State)?,
            data: &self.bytes[offset..(offset + 64).min(self.len)],
        })
    }
}

struct Rx {
    bytes: [u8; ORIGIN_REAUTH_RECOVERY_MAX_LOGICAL_BYTES],
    transaction: u64,
    stage: u8,
    total: u16,
    mask: u8,
    expiry: u64,
}
impl Rx {
    const EMPTY: Self = Self {
        bytes: [0; ORIGIN_REAUTH_RECOVERY_MAX_LOGICAL_BYTES],
        transaction: 0,
        stage: 0,
        total: 0,
        mask: 0,
        expiry: 0,
    };

    fn insert(&mut self, f: OriginReauthFragment<'_>, now: u64, deadline: u64) -> Result<bool> {
        if now >= self.expiry {
            self.mask = 0;
        }
        if self.mask == 0 {
            self.transaction = f.transaction;
            self.stage = f.stage;
            self.total = f.total_bytes;
            self.expiry = deadline;
        }
        if (self.transaction, self.stage, self.total) != (f.transaction, f.stage, f.total_bytes) {
            return Err(Error::Replay);
        }
        let offset = usize::from(f.index) * 64;
        let area = &mut self.bytes[offset..offset + f.data.len()];
        let bit = 1 << f.index;
        if self.mask & bit != 0 {
            return if area == f.data {
                Ok(false)
            } else {
                Err(Error::Security)
            };
        }
        area.copy_from_slice(f.data);
        self.mask |= bit;
        Ok(self.mask == (1 << self.total.div_ceil(64)) - 1)
    }
}

struct RetainedSplit {
    flight: OriginReauthSessionPlan,
    baseline: DurabilityBase,
    proofs: [u8; 128],
    committed: Option<PersistenceProof>,
}
impl RetainedSplit {
    fn evidence(&self, proof_bytes: usize) -> OriginReauthRecoveryEvidence<'_> {
        OriginReauthRecoveryEvidence {
            previous_flight: self.flight,
            original_base: &self.baseline,
            hello_challenge: HandshakeProof {
                bytes: &self.proofs[..2 * proof_bytes],
            },
            committed: self.committed,
        }
    }
    fn wire(&self, record: OriginReauthRecord) -> OriginReauthRecoveryRecord {
        let old = self.flight.record;
        OriginReauthRecoveryRecord {
            record,
            responder_session: if record.stage == 0 {
                0
            } else {
                old.previous_session
            },
            responder_origin_key_generation: if record.stage == 0 {
                0
            } else {
                old.previous_origin_key_generation
            },
            responder_transcript_digest: if record.stage == 0 {
                [0; 32]
            } else {
                old.previous_transcript_digest
            },
        }
    }
    fn accepts_wire(&self, record: OriginReauthRecord, high: HandshakeCandidate) -> bool {
        let old = self.flight.record;
        record.transaction > old.transaction
            && record.initiator_nonce != old.initiator_nonce
            && record.responder_nonce != old.responder_nonce
            && record.previous_session == high.session_generation.get()
            && record.previous_origin_key_generation == high.origin_tx.key_generation
            && record.previous_transcript_digest == high.transcript_digest
            && record.origin_suite == old.origin_suite
            && record.origin_keys == old.origin_keys
    }
}

/// Fixed one-transaction Owner; no allocation and no access through `CommandPort`.
pub struct RoutedOriginReauth {
    config: RoutedOriginReauthConfig,
    lease: Option<u32>,
    assembly_owner: Option<(usize, usize)>,
    phase: Phase,
    record: Option<OriginReauthRecord>,
    frozen_base: Option<DurabilityBase>,
    parents: Option<crate::route_runtime::OriginControlParents>,
    recovery: Option<RetainedSplit>,
    original_hello: [u8; 64],
    original_commit: Option<PersistenceProof>,
    cold_domain: Option<DomainKey>,
    cold_prewrite: Option<(
        cold::EvidenceWrite,
        SessionHandle,
        ucn_security::SessionDurabilityRequirement,
    )>,
    match_margin: u64,
    start: u64,
    deadline: u64,
    operation: u32,
    crypto_spent: u32,
    attempts: u16,
    work: Option<(SessionHandle, PersistenceHandle)>,
    proof_consumed: bool,
    active: Option<SessionHandle>,
    counter_ready: bool,
    reason: Option<Error>,
    proofs: [u8; 128],
    signed: [u8; ORIGIN_REAUTH_RECOVERY_SIGN_BYTES],
    body: [u8; SESSION_RECORD_BYTES],
    digest: ucn_digest::DigestWorkspace,
    codec: CodecWorkspace,
    tx: Tx,
    rx: Rx,
}
impl RoutedOriginReauth {
    /// Prepare the bounded lane. No networking or media occurs until the first visit.
    /// # Errors
    /// Invalid domain, nonces, deadline or retry bounds reject.
    pub fn new(config: RoutedOriginReauthConfig) -> Result<Self> {
        if config.domain.kind != DomainKind::SecurityHighWater
            || config.nonce == 0
            || config.initiator != (config.transaction != 0)
            || !(1..=i64::MAX as u64).contains(&config.timeout_us)
            || !(1..=i64::MAX as u64).contains(&config.session_lifetime_us)
            || config.session_lifetime_us <= config.timeout_us
            || config.retry_us == 0
            || config.retry_us >= config.timeout_us
            || !(16..=16383).contains(&config.max_attempts)
            || !(16..=64).contains(&config.proof_bytes)
        {
            return Err(Error::Config);
        }
        Ok(Self {
            config,
            lease: None,
            assembly_owner: None,
            phase: Phase::Idle,
            record: None,
            frozen_base: None,
            parents: None,
            recovery: None,
            original_hello: [0; 64],
            original_commit: None,
            cold_domain: None,
            cold_prewrite: None,
            match_margin: 0,
            start: 0,
            deadline: 0,
            operation: 1,
            crypto_spent: 0,
            attempts: 0,
            work: None,
            proof_consumed: false,
            active: None,
            counter_ready: false,
            reason: None,
            proofs: [0; 128],
            signed: [0; ORIGIN_REAUTH_RECOVERY_SIGN_BYTES],
            body: [0; SESSION_RECORD_BYTES],
            digest: ucn_digest::DigestWorkspace::new(),
            codec: CodecWorkspace::new(),
            tx: Tx::EMPTY,
            rx: Rx::EMPTY,
        })
    }

    /// Opt this original V1 initiator into a separately configured cold evidence domain.
    /// # Errors
    /// After the first drive, on the responder, or with an invalid domain returns an error.
    pub fn enable_cold_evidence(&mut self, domain: DomainKey) -> Result<()> {
        if self.phase != Phase::Idle
            || self.assembly_owner.is_some()
            || !self.config.initiator
            || self.cold_domain.is_some()
            || domain.kind != DomainKind::ProductConfig
            || DomainKey::new(domain.kind, domain.id).is_err()
            || domain.id == self.config.domain.id
        {
            return Err(Error::Config);
        }
        self.cold_domain = Some(domain);
        Ok(())
    }

    /// Locally installed Session, never an assertion about the remote endpoint's application.
    #[must_use]
    pub fn installed(&self) -> Option<SessionHandle> {
        if self.phase == Phase::Final {
            self.active
        } else {
            None
        }
    }

    /// Request one same-Root recovery after the original transaction timed out.
    /// Subsequent Owner visits revalidate the retained evidence against real Foundation readback.
    /// # Errors
    /// Premature/expired, already used, mismatched role, unresolved holders or missing evidence rejects.
    pub fn rearm_recovery(&mut self, new_tx: u64, fresh_nonce: u64, now: u64) -> Result<()> {
        if self.recovery.is_some()
            || self.phase != Phase::Failed
            || self.reason != Some(Error::Timeout)
            || self.lease.is_some()
            || self.work.is_some()
            || self.active.is_some()
            || self.tx.pending
            || self.proof_consumed
            || self.assembly_owner.is_none()
            || now < self.deadline
            || self.config.initiator != (new_tx != 0)
            || fresh_nonce == 0
            || fresh_nonce == self.config.nonce
            || self.config.initiator != self.original_commit.is_some()
        {
            return Err(Error::State);
        }
        let base = self.frozen_base.ok_or(Error::State)?;
        let old = self.record.ok_or(Error::State)?;
        if (self.config.initiator && (old.stage != 2 || new_tx <= old.transaction))
            || (!self.config.initiator && old.stage != 1)
            || old.responder_nonce == 0
        {
            return Err(Error::State);
        }
        let parent_deadline_us = self.parents.as_ref().ok_or(Error::State)?.deadline();
        let grace = self
            .deadline
            .checked_add(self.config.timeout_us)
            .ok_or(Error::Exhausted)?
            .min(parent_deadline_us);
        if now >= grace {
            return Err(Error::Timeout);
        }
        let new_deadline = now
            .checked_add(self.config.timeout_us)
            .ok_or(Error::Exhausted)?;
        now.checked_add(self.config.session_lifetime_us)
            .ok_or(Error::Exhausted)?;
        if self.match_margin <= self.config.timeout_us
            || new_deadline >= parent_deadline_us
            || now.checked_add(self.match_margin).ok_or(Error::Exhausted)? >= parent_deadline_us
        {
            return Err(Error::Security);
        }
        let n = usize::from(self.config.proof_bytes);
        let mut proofs = [0; 128];
        proofs[..n].copy_from_slice(&self.original_hello[..n]);
        proofs[n..2 * n].copy_from_slice(&self.proofs[..n]);
        self.recovery = Some(RetainedSplit {
            flight: OriginReauthSessionPlan {
                record: OriginReauthRecord { stage: 2, ..old },
                initiator: self.config.initiator,
                started_us: self.start,
                parent_deadline_us,
            },
            baseline: base,
            proofs,
            committed: self.original_commit.take(),
        });
        self.config.transaction = new_tx;
        self.config.nonce = fresh_nonce;
        self.phase = Phase::Idle;
        self.record = None;
        self.frozen_base = None;
        self.start = now;
        self.deadline = new_deadline;
        self.attempts = 0;
        self.crypto_spent = 0;
        self.counter_ready = false;
        self.reason = None;
        self.original_hello.fill(0);
        self.proofs.fill(0);
        self.tx = Tx::EMPTY;
        self.rx = Rx::EMPTY;
        Ok(())
    }

    fn record_bytes(&self) -> usize {
        if self.recovery.is_some() {
            ORIGIN_REAUTH_RECOVERY_RECORD_BYTES
        } else {
            ORIGIN_REAUTH_RECORD_BYTES
        }
    }

    fn claim(&mut self, owner: u32) -> Result<CallbackClaim> {
        let operation = self.operation;
        // The same fixed cap covers signature work during a responder's idle phase;
        // an attacker cannot extend it by restarting a partial or invalid assembly.
        if self.crypto_spent >= u32::from(self.config.max_attempts) * 4 {
            return Err(Error::Exhausted);
        }
        self.crypto_spent += 1;
        self.operation = self.operation.checked_add(1).ok_or(Error::Exhausted)?;
        CallbackClaim::new(owner, operation, 1, 0x0520)
    }

    fn signature(
        &mut self,
        record: OriginReauthRecord,
        gate: &CallbackGate,
        owner: u32,
        signer: &mut impl PeerReauthProvider,
        now: u64,
    ) -> Result<()> {
        if self.tx.pending {
            return Err(Error::State);
        }
        let record_bytes = self.record_bytes();
        let signed_bytes = if let Some(retained) = &self.recovery {
            let wire = retained.wire(record);
            wire.signing_message(&mut self.signed)?;
            wire.encode(&mut self.tx.bytes[..record_bytes])?;
            ORIGIN_REAUTH_RECOVERY_SIGN_BYTES
        } else {
            record.signing_message(
                (&mut self.signed[..ORIGIN_REAUTH_SIGN_BYTES])
                    .try_into()
                    .map_err(|_| Error::State)?,
            )?;
            record.encode(&mut self.tx.bytes[..record_bytes])?;
            ORIGIN_REAUTH_SIGN_BYTES
        };
        let claim = self.claim(owner)?;
        let lease = gate.try_enter(claim)?;
        let proof_len = usize::from(self.config.proof_bytes);
        let principal = if record.stage & 1 == 0 {
            record.initiator.principal
        } else {
            record.responder.principal
        };
        let signature_result = signer.sign_reauth(
            principal,
            &self.signed[..signed_bytes],
            &mut self.tx.bytes[record_bytes + 1..],
        );
        gate.leave(lease)?;
        if signature_result? != proof_len {
            return Err(Error::Security);
        }
        let proof = &self.tx.bytes[record_bytes + 1..record_bytes + 1 + proof_len];
        if record.stage == 0 && self.recovery.is_none() {
            self.original_hello[..proof_len].copy_from_slice(proof);
        }
        if record.stage == 1 || record.stage == 2 {
            let offset = if record.stage == 1 { 0 } else { proof_len };
            self.proofs[offset..offset + proof_len].copy_from_slice(proof);
        }
        self.tx.bytes[record_bytes] = self.config.proof_bytes;
        self.tx.len = record_bytes + 1 + proof_len;
        self.tx.stage = record.stage;
        self.tx.due = now;
        self.tx.index = 0;
        self.tx.whole_sent = false;
        Ok(())
    }

    fn expected_stage(&self) -> Option<u8> {
        match self.phase {
            Phase::Idle if !self.config.initiator => Some(0),
            Phase::WaitChallenge => Some(1),
            Phase::WaitResponse => Some(2),
            Phase::WaitAccept => Some(3),
            _ => None,
        }
    }

    fn accept_complete(
        &mut self,
        gate: &CallbackGate,
        owner: u32,
        signer: &mut impl PeerReauthProvider,
        route: RoutedOriginControlRoute,
        realm: ucn_types::RealmId,
        width: ucn_types::AddressWidth,
    ) -> Result<OriginReauthRecord> {
        self.rx.mask = 0; // Bad complete packets cannot indefinitely occupy the one slot.
        let record_bytes = self.record_bytes();
        let (record, signed_bytes) = if let Some(retained) = &self.recovery {
            let wire = OriginReauthRecoveryRecord::decode(&self.rx.bytes[..record_bytes])?;
            if retained.wire(wire.record) != wire {
                return Err(Error::Replay);
            }
            wire.signing_message(&mut self.signed)?;
            (wire.record, ORIGIN_REAUTH_RECOVERY_SIGN_BYTES)
        } else {
            let record = OriginReauthRecord::decode(&self.rx.bytes[..record_bytes])?;
            record.signing_message(
                (&mut self.signed[..ORIGIN_REAUTH_SIGN_BYTES])
                    .try_into()
                    .map_err(|_| Error::State)?,
            )?;
            (record, ORIGIN_REAUTH_SIGN_BYTES)
        };
        let n = usize::from(self.config.proof_bytes);
        if usize::from(self.rx.total) != record_bytes + 1 + n
            || self.rx.bytes[record_bytes] != self.config.proof_bytes
            || record.transaction != self.rx.transaction
            || record.stage != self.rx.stage
            || self.expected_stage() != Some(record.stage)
            || record.realm != realm
            || record.width != width
            || record.service != route.service
            || [record.initiator, record.responder] != route.pair
            || record.session_max_duration_us != self.config.session_lifetime_us
        {
            return Err(Error::Malformed);
        }
        if let Some(old) = self.record {
            let old = OriginReauthRecord {
                stage: record.stage,
                responder_nonce: if self.phase == Phase::WaitChallenge {
                    record.responder_nonce
                } else {
                    old.responder_nonce
                },
                ..old
            };
            if old != record {
                return Err(Error::Replay);
            }
        }
        let remote = route.pair[usize::from(self.config.initiator)].principal;
        let claim = self.claim(owner)?;
        let proof = &self.rx.bytes[record_bytes + 1..record_bytes + 1 + n];
        let lease = gate.try_enter(claim)?;
        let verified = signer.verify_reauth(remote, &self.signed[..signed_bytes], proof);
        gate.leave(lease)?;
        verified?;
        if record.stage == 0 && self.recovery.is_none() {
            self.original_hello[..n].copy_from_slice(proof);
        }
        if record.stage == 1 || record.stage == 2 {
            let offset = if record.stage == 1 { 0 } else { n };
            self.proofs[offset..offset + n].copy_from_slice(proof);
        }
        Ok(record)
    }

    fn claim_lane(&mut self, current: &mut Option<u32>, next: &mut u32) -> Result<()> {
        if self.lease.is_some() || current.is_some() {
            return Err(Error::State);
        }
        let id = *next;
        *next = next.checked_add(1).ok_or(Error::Exhausted)?;
        self.lease = Some(id);
        *current = Some(id);
        Ok(())
    }

    fn release_lane(&mut self, owner: &mut Option<u32>) {
        if self.lease.is_some() && *owner == self.lease {
            *owner = None;
        }
        self.lease = None;
    }

    fn base<const D: usize, const Q: usize, const Z: usize>(
        &mut self,
        media: &PersistenceOwner<'_, D, Q, Z>,
        runtime: u32,
        caller: u16,
        deadline: u64,
    ) -> Result<DurabilityBase> {
        let view = media.domain_get(self.config.domain)?;
        if view.record_generation == 0 {
            return Err(Error::Replay);
        }
        let len = media.copy_body(self.config.domain, &mut self.body)?;
        DurabilityBase::from_view(
            runtime,
            caller,
            view,
            &self.body[..len],
            deadline,
            if self.recovery.is_some() { 2 } else { 1 },
            &mut self.codec,
        )
    }

    fn check_history<const S: usize, const R: usize>(
        &mut self,
        security: &SecurityOwner<'_, S, R>,
        facts: CurrentFacts,
        base: &DurabilityBase,
        fenced: bool,
    ) -> Result<HandshakeCandidate> {
        if let Some(retained) = &self.recovery {
            return security.check_origin_reauth_recovery_history(
                self.config.predecessor,
                facts,
                base,
                retained.evidence(usize::from(self.config.proof_bytes)),
                fenced || self.config.initiator,
                &mut self.digest,
            );
        }
        security.check_origin_reauth_predecessor(self.config.predecessor, facts, base, fenced)?;
        base.previous_session().ok_or(Error::Replay)
    }
}

impl<
    'g,
    DR: PeerTxDriver,
    CP: CryptoProvider,
    CB: RoutedCounterBank,
    Media: PersistenceProvider,
    Sign: PeerReauthProvider,
    Acl: FnOnce(&HandshakeCandidate) -> Result<&'g [AclRule]>,
    const P: usize,
    const C: usize,
    const Q: usize,
    const A: usize,
    const E: usize,
    const B: usize,
    const D: usize,
    const V: usize,
    const RR: usize,
    const SS: usize,
    const N: usize,
    const S: usize,
    const R: usize,
    const K: usize,
    const L: usize,
    const T: usize,
    const X: usize,
    const W: usize,
    const MD: usize,
    const MQ: usize,
    const MZ: usize,
> BackendMaintenance<DriveRoutedOriginReauth<'_, '_, MD, MQ, MZ, Media, Sign, Acl>>
    for NativeRoutedBackend<
        '_,
        'g,
        '_,
        DR,
        CP,
        CB,
        P,
        C,
        Q,
        A,
        E,
        B,
        D,
        V,
        RR,
        SS,
        N,
        S,
        R,
        K,
        L,
        T,
        X,
        W,
    >
{
    type Output = Option<SessionHandle>;

    #[allow(clippy::too_many_lines)] // One bounded Owner dispatch; stages cannot reenter or bypass it.
    fn maintain<const CHANNELS: usize>(
        &mut self,
        command: DriveRoutedOriginReauth<'_, '_, MD, MQ, MZ, Media, Sign, Acl>,
        facade: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<Self::Output> {
        let DriveRoutedOriginReauth {
            state: s,
            persistence,
            store,
            signer,
            configure_acl,
        } = command;
        if now == 0 || now < self.now || self.lifecycle != ucn_core::Lifecycle::Running {
            return Err(Error::State);
        }
        if s.recovery.is_some() && now < s.start {
            return Err(Error::State);
        }
        if s.lease != self.origin_reauth_lease || self.reauth_lane.is_some() {
            if s.phase == Phase::Final && s.lease.is_none() {
                return Ok(s.installed());
            }
            return Err(Error::State);
        }
        let route = self
            .node
            .registered_origin_reauth_route()
            .ok_or(Error::Policy)?;
        let local = route.pair[usize::from(!s.config.initiator)];
        let remote = route.pair[usize::from(s.config.initiator)];
        if self.local.address != local.address || self.local.binding != local.generation {
            return Err(Error::Security);
        }
        let key = (
            core::ptr::from_ref(&*self.node).addr(),
            core::ptr::from_ref(&*persistence).addr(),
        );
        if s.assembly_owner.is_some_and(|owner| owner != key) {
            return Err(Error::State);
        }
        s.assembly_owner = Some(key);
        let predecessor = s.config.predecessor;
        if s.phase == Phase::Idle && s.recovery.is_some() && now >= s.deadline {
            s.phase = Phase::Failed;
            s.reason = Some(Error::Timeout);
        }
        let margin = if s.phase == Phase::Idle {
            let margin = self.validate_origin_retry_margin(predecessor, s.config.timeout_us)?;
            let whole = s
                .config
                .timeout_us
                .checked_add(margin)
                .ok_or(Error::Exhausted)?;
            let (_, deadline) =
                self.node
                    .routed_origin_parents(predecessor, self.io.identity, now)?;
            let started = if s.recovery.is_some() { s.start } else { now };
            if s.config.session_lifetime_us <= whole
                || deadline <= started.checked_add(whole).ok_or(Error::Exhausted)?
                || (s.recovery.is_some() && s.match_margin != whole)
            {
                return Err(Error::Config);
            }
            started
                .checked_add(s.config.session_lifetime_us)
                .ok_or(Error::Exhausted)?;
            whole
        } else {
            0
        };
        let gate = self.io.security.callback_gate();
        let runtime = self.io.security.runtime_instance();
        let caller = self.io.security.persistence_caller_instance();
        self.now = now;

        if s.tx.pending {
            let Some(outcome) = self.node.retire_origin_reauth_fragment()? else {
                return Ok(s.installed());
            };
            s.tx.pending = false;
            if outcome == DatagramOutcome::LocalSuccess {
                s.tx.index += 1;
                if usize::from(s.tx.index) * 64 >= s.tx.len {
                    s.tx.whole_sent = true;
                }
            } else {
                s.tx.index = u8::try_from(s.tx.len.div_ceil(64)).map_err(|_| Error::State)?;
            }
            if usize::from(s.tx.index) * 64 >= s.tx.len {
                s.tx.index = 0;
                s.tx.due = now.checked_add(s.config.retry_us).ok_or(Error::Exhausted)?;
            }
        }
        if let Some(parents) = &s.parents {
            if let Err(err) = parents.check(self.io.identity, now) {
                if s.phase == Phase::Final {
                    s.tx.len = 0;
                } else {
                    s.phase = Phase::Failed;
                    s.reason.get_or_insert(err);
                }
            }
        }
        if s.start != 0 && now >= s.deadline && s.phase != Phase::Final {
            s.phase = Phase::Failed;
            s.reason.get_or_insert(Error::Timeout);
        }

        if s.cold_prewrite.is_some() {
            let result = {
                let (pending, _, _) = s.cold_prewrite.as_ref().ok_or(Error::State)?;
                pending.drive(persistence, store, now)?
            };
            match result {
                None => return Ok(None),
                Some(evidence) => {
                    let (_, handle, requirement) = s.cold_prewrite.take().ok_or(Error::State)?;
                    let stage = (|| {
                        evidence?;
                        if s.phase == Phase::Failed {
                            return Err(s.reason.unwrap_or(Error::State));
                        }
                        let (facts, _) =
                            self.node
                                .routed_origin_parents(predecessor, self.io.identity, now)?;
                        let base = s.base(persistence, runtime, caller, s.deadline)?;
                        if s.frozen_base != Some(base) {
                            return Err(Error::Replay);
                        }
                        s.check_history(self.io.security, facts, &base, true)?;
                        persistence.submit(&requirement.persistence_request(), now)
                    })();
                    match stage {
                        Ok(holder) => {
                            s.work = Some((handle, holder));
                            s.phase = Phase::Persisting;
                            self.io.security.bind_persistence(handle, holder)?;
                            return Ok(None);
                        }
                        Err(err) => {
                            self.io.security.fence(handle)?;
                            self.io.security.retire_fenced(handle)?;
                            s.phase = Phase::Failed;
                            s.reason = Some(err);
                        }
                    }
                }
            }
        }
        if let Some((handle, holder)) = s.work {
            persistence.step(store, now, 1)?;
            let view = persistence.request_get(holder)?;
            if view.state == RequestState::Failed {
                self.io.security.fence(handle)?;
                self.io.security.retire_fenced(handle)?;
                persistence.failed_retire(holder)?;
                s.work = None;
                s.phase = Phase::Failed;
                s.reason = Some(view.terminal_error.unwrap_or(Error::State));
            } else if view.state == RequestState::ProofReady {
                if !s.proof_consumed {
                    if s.phase != Phase::Failed {
                        let activation = self
                            .node
                            .routed_origin_parents(predecessor, self.io.identity, now)
                            .and_then(|(facts, _)| {
                                let proof = persistence.proof_get(holder)?;
                                self.io.security.activate(handle, holder, proof, facts)?;
                                Ok(proof)
                            });
                        match activation {
                            Err(error) => {
                                s.phase = Phase::Failed;
                                s.reason = Some(error);
                            }
                            Ok(proof) => {
                                if s.recovery.is_none() && s.config.initiator {
                                    s.original_commit = Some(proof);
                                }
                                s.active = Some(handle);
                            }
                        }
                    }
                    if s.phase == Phase::Failed {
                        self.io.security.fence(handle)?;
                        self.io.security.retire_fenced(handle)?;
                    }
                    s.proof_consumed = true;
                }
                persistence.proof_retire(holder)?;
                s.work = None;
                s.proof_consumed = false;
                if s.phase != Phase::Failed {
                    s.phase = if s.config.initiator {
                        Phase::WaitAccept
                    } else {
                        Phase::SendAccept
                    };
                }
            } else {
                return Ok(None);
            }
        }
        if s.phase == Phase::Failed {
            if let Some(handle) = s.active {
                self.io.security.fence(handle)?;
                self.io.security.retire_fenced(handle)?;
                s.active = None;
            }
            s.release_lane(&mut self.origin_reauth_lease);
            return Err(s.reason.unwrap_or(Error::State));
        }
        if s.phase == Phase::Final
            && (s.tx.len == 0 || now >= s.deadline || s.attempts >= s.config.max_attempts)
        {
            s.release_lane(&mut self.origin_reauth_lease);
            return Ok(s.installed());
        }
        if s.phase == Phase::Idle && s.config.initiator {
            let (facts, parent_deadline) =
                self.node
                    .routed_origin_parents(predecessor, self.io.identity, now)?;
            if facts.local != local || facts.peer != remote {
                return Err(Error::Security);
            }
            let (started, end) = if s.recovery.is_some() {
                (s.start, s.deadline)
            } else {
                (
                    now,
                    now.checked_add(s.config.timeout_us)
                        .ok_or(Error::Exhausted)?
                        .min(parent_deadline),
                )
            };
            let parents = if s.recovery.is_none() {
                Some(self.node.capture_origin_control_parents(
                    predecessor,
                    self.io.identity,
                    now,
                )?)
            } else {
                None
            };
            // Require live evidence until a mutually authenticated flight authorizes fencing.
            let base = s.base(persistence, runtime, caller, end)?;
            let prior = s.check_history(self.io.security, facts, &base, false)?;
            if prior.local != local
                || prior.peer != remote
                || prior.hop_profile != HopProfile::H0
                || prior.origin_tx.key_generation != prior.origin_rx.key_generation
            {
                return Err(Error::Security);
            }
            let record = OriginReauthRecord {
                stage: 0,
                width: self.io.security.address_width(),
                realm: self.io.security.realm(),
                service: route.service,
                origin_suite: prior.origin_tx.suite as u8,
                origin_keys: [prior.origin_tx.key_id.get(), prior.origin_rx.key_id.get()],
                initiator: local,
                responder: remote,
                previous_session: prior.session_generation.get(),
                previous_origin_key_generation: prior.origin_tx.key_generation,
                previous_transcript_digest: prior.transcript_digest,
                next_session: prior.session_generation.checked_next()?.get(),
                next_origin_key_generation: prior
                    .origin_tx
                    .key_generation
                    .checked_add(1)
                    .ok_or(Error::Exhausted)?,
                transaction: s.config.transaction,
                initiator_nonce: s.config.nonce,
                responder_nonce: 0,
                session_max_duration_us: s.config.session_lifetime_us,
            };
            s.signature(record, gate, runtime, signer, now)?;
            s.claim_lane(
                &mut self.origin_reauth_lease,
                &mut self.next_origin_reauth_lease,
            )?;
            s.start = started;
            s.deadline = end;
            s.record = Some(record);
            s.frozen_base = Some(base);
            if let Some(parents) = parents {
                s.parents = Some(parents);
                s.match_margin = margin;
            }
            s.phase = Phase::WaitChallenge;
        }

        if let Some(incoming) = self.node.take_origin_reauth_fragment() {
            let f = incoming.decode()?;
            let end = if s.start == 0 {
                now.checked_add(s.config.timeout_us)
                    .ok_or(Error::Exhausted)?
            } else {
                s.deadline
            };
            let authenticated = if s.expected_stage() == Some(f.stage)
                && usize::from(f.total_bytes)
                    == s.record_bytes() + 1 + usize::from(s.config.proof_bytes)
                && s.recovery
                    .as_ref()
                    .is_none_or(|retained| f.transaction > retained.flight.record.transaction)
                && incoming.source == remote
                && incoming.destination == local
                && now < incoming.deadline
                && now < end
                && s.record.is_none_or(|r| r.transaction == f.transaction)
                && s.rx.insert(f, now, end).unwrap_or(false)
            {
                s.accept_complete(
                    gate,
                    runtime,
                    signer,
                    route,
                    self.io.security.realm(),
                    self.io.security.address_width(),
                )
                .ok()
            } else {
                None
            };
            if let Some(record) = authenticated {
                match s.phase {
                    Phase::Idle => {
                        let (facts, parent) =
                            self.node
                                .routed_origin_parents(predecessor, self.io.identity, now)?;
                        let (started, end) = if s.recovery.is_some() {
                            (s.start, s.deadline)
                        } else {
                            (now, end.min(parent))
                        };
                        if parent <= started.checked_add(margin).ok_or(Error::Exhausted)? {
                            return Err(Error::Security);
                        }
                        let parents = if s.recovery.is_none() {
                            Some(self.node.capture_origin_control_parents(
                                predecessor,
                                self.io.identity,
                                now,
                            )?)
                        } else {
                            None
                        };
                        let base = s.base(persistence, runtime, caller, end)?;
                        let high = s.check_history(self.io.security, facts, &base, false)?;
                        let prior = base.previous_session().ok_or(Error::Replay)?;
                        let challenge = OriginReauthRecord {
                            stage: 1,
                            responder_nonce: s.config.nonce,
                            ..record
                        };
                        let plan = OriginReauthSessionPlan {
                            record: OriginReauthRecord {
                                stage: 2,
                                ..challenge
                            },
                            initiator: false,
                            started_us: started,
                            parent_deadline_us: parent,
                        };
                        if let Some(retained) = &s.recovery {
                            if !retained.accepts_wire(challenge, high) {
                                return Err(Error::Security);
                            }
                            OriginReauthRecoveryPlan {
                                record: retained.wire(plan.record),
                                initiator: false,
                                started_us: plan.started_us,
                                parent_deadline_us: plan.parent_deadline_us,
                            }
                            .candidate(prior, &mut s.digest)?;
                        } else {
                            plan.candidate(prior, &mut s.digest)?;
                        }
                        s.signature(challenge, gate, runtime, signer, now)?;
                        s.claim_lane(
                            &mut self.origin_reauth_lease,
                            &mut self.next_origin_reauth_lease,
                        )?;
                        s.start = started;
                        s.deadline = end;
                        s.record = Some(challenge);
                        s.frozen_base = Some(base);
                        if let Some(parents) = parents {
                            s.parents = Some(parents);
                            s.match_margin = margin;
                        }
                        s.phase = Phase::WaitResponse;
                    }
                    Phase::WaitChallenge => {
                        if let Some(retained) = &s.recovery {
                            let base = s.frozen_base.ok_or(Error::State)?;
                            let high = base.previous_session().ok_or(Error::Replay)?;
                            if !retained.accepts_wire(record, high) {
                                return Err(Error::Security);
                            }
                        }
                        let response = OriginReauthRecord { stage: 2, ..record };
                        s.signature(response, gate, runtime, signer, now)?;
                        s.record = Some(response);
                        s.phase = Phase::Fence;
                    }
                    Phase::WaitResponse => {
                        s.record = Some(record);
                        s.phase = Phase::Fence;
                    }
                    Phase::WaitAccept => {
                        s.phase = Phase::Install;
                    }
                    _ => {}
                }
            }
        }

        if s.phase == Phase::Fence {
            let (facts, _) = self
                .node
                .routed_origin_parents(predecessor, self.io.identity, now)?;
            let base = s.base(persistence, runtime, caller, s.deadline)?;
            if s.frozen_base != Some(base) {
                return Err(Error::Replay);
            }
            s.check_history(self.io.security, facts, &base, false)?;
            self.maintain(RoutedOriginControl::Fence(predecessor), facade, now)?;
            s.phase = Phase::Drain;
            return Ok(None);
        }
        if s.phase == Phase::Drain {
            // One visit checks the facade and adapter barrier before any Foundation write.
            let (facts, parent) =
                self.node
                    .routed_origin_parents(predecessor, self.io.identity, now)?;
            let base = s.base(persistence, runtime, caller, s.deadline)?;
            if s.frozen_base != Some(base) {
                return Err(Error::Replay);
            }
            s.check_history(self.io.security, facts, &base, true)?;
            let plan = OriginReauthSessionPlan {
                record: s.record.ok_or(Error::State)?,
                initiator: s.config.initiator,
                started_us: s.start,
                parent_deadline_us: parent,
            };
            let recovery_plan = s
                .recovery
                .as_ref()
                .map(|retained| OriginReauthRecoveryPlan {
                    record: retained.wire(plan.record),
                    initiator: plan.initiator,
                    started_us: plan.started_us,
                    parent_deadline_us: plan.parent_deadline_us,
                });
            let prior = base.previous_session().ok_or(Error::Replay)?;
            let candidate = if let Some(next) = recovery_plan {
                next.candidate(prior, &mut s.digest)?
            } else {
                plan.candidate(prior, &mut s.digest)?
            };
            match self.preflight_autonomous_origin(predecessor, &facade, |_, _| Ok(())) {
                Ok(()) => {}
                Err(Error::State) => return Ok(None),
                Err(e) => return Err(e),
            }
            let claim = s.claim(runtime)?;
            let lease = gate.try_enter(claim)?;
            let acl = configure_acl(&candidate);
            gate.leave(lease)?;
            let acl = acl?;
            self.preflight_autonomous_origin(predecessor, &facade, |service, direction| {
                if acl.iter().any(|rule| {
                    rule.peer_principal == remote.principal
                        && rule.peer_binding_generation == remote.generation
                        && rule.context_fingerprint == candidate.origin_fingerprint
                        && rule.service == service
                        && rule.protocol_opcode == 0
                        && rule.direction == direction
                }) {
                    Ok(())
                } else {
                    Err(Error::Access)
                }
            })?;
            let n = 2 * usize::from(s.config.proof_bytes);
            // Security re-verifies both signatures and calls the cryptography Provider.
            // Reserve their budget before entering the composite callback chain.
            s.claim(runtime)?;
            s.claim(runtime)?;
            s.claim(runtime)?;
            let (handle, requirement) = if let Some(next) = recovery_plan {
                // Recovery additionally re-verifies the original signed pair.
                s.claim(runtime)?;
                s.claim(runtime)?;
                let retained = s.recovery.as_ref().ok_or(Error::State)?;
                self.io.security.prepare_origin_reauth_recovery_session(
                    self.io.crypto,
                    signer,
                    next,
                    predecessor,
                    HandshakeProof {
                        bytes: &s.proofs[..n],
                    },
                    base,
                    facts,
                    retained.evidence(usize::from(s.config.proof_bytes)),
                    &mut s.digest,
                )?
            } else {
                self.io.security.prepare_origin_reauth_session(
                    self.io.crypto,
                    signer,
                    plan,
                    HandshakeProof {
                        bytes: &s.proofs[..n],
                    },
                    base,
                    facts,
                    &mut s.digest,
                )?
            };
            let request = requirement.persistence_request();
            let holder = (|| {
                self.io.security.bind_session_acl(handle, acl)?;
                if let Some(domain) = s.cold_domain.filter(|_| s.recovery.is_none()) {
                    let a = self.io.identity.authority_view(now)?.epoch();
                    let n = usize::from(s.config.proof_bytes);
                    let evidence = ucn_security::OriginColdEvidence::prepared(
                        ucn_security::OriginColdEvidenceBinding {
                            session_domain_id: request.domain.id,
                            record_generation: request
                                .expected_record_generation
                                .checked_add(1)
                                .ok_or(Error::Exhausted)?,
                            foundation_transaction: request.foundation_transaction_id,
                            session_body_digest: requirement.published_body_digest(),
                            previous_body_digest: request.expected_body_digest,
                            authority_principal: a.authority_principal.bytes(),
                            authority_generation: a.authority_generation.get(),
                        },
                        plan.record,
                        &s.original_hello[..n],
                        &s.proofs[..n],
                    )?;
                    let write = cold::EvidenceWrite::submit(
                        persistence,
                        cold::EvidenceContext {
                            runtime: request.runtime_instance,
                            caller: request.caller_owner_instance,
                            deadline: request.absolute_deadline_us,
                            continuation: request.volatile_continuation,
                        },
                        domain,
                        &evidence,
                        now,
                        &mut s.codec,
                    )?;
                    s.cold_prewrite = Some((write, handle, requirement));
                    s.phase = Phase::Evidence;
                    return Ok(None);
                }
                Ok(Some(persistence.submit(&request, now)?))
            })();
            let holder = match holder {
                Ok(Some(holder)) => holder,
                Ok(None) => return Ok(None),
                Err(err) => {
                    self.io.security.fence(handle)?;
                    self.io.security.retire_fenced(handle)?;
                    return Err(err);
                }
            };
            s.work = Some((handle, holder));
            s.phase = Phase::Persisting;
            self.io.security.bind_persistence(handle, holder)?;
            return Ok(None);
        }

        if matches!(s.phase, Phase::SendAccept | Phase::Install) && !s.counter_ready {
            let next = s.active.ok_or(Error::State)?;
            let (facts, _) = self
                .node
                .routed_origin_parents(predecessor, self.io.identity, now)?;
            let fingerprint = self.io.security.context_fingerprints(next, facts)?.0;
            self.preflight_autonomous_origin(predecessor, &facade, |service, direction| {
                self.io.security.authorize(
                    AccessRequest {
                        session: next,
                        context_fingerprint: fingerprint,
                        service,
                        protocol_opcode: 0,
                        direction,
                    },
                    facts,
                )
            })?;
            self.io
                .counters
                .bind_routed_origin_successor(predecessor, next)?;
            self.io.counters.origin(next)?.preview()?;
            s.counter_ready = true;
        }
        if s.phase == Phase::SendAccept && s.tx.stage != 3 {
            let accept = OriginReauthRecord {
                stage: 3,
                ..s.record.ok_or(Error::State)?
            };
            s.signature(accept, gate, runtime, signer, now)?;
        }
        if s.phase == Phase::SendAccept && s.tx.whole_sent {
            s.phase = Phase::Install;
        }
        if s.phase == Phase::Install {
            let next = s.active.ok_or(Error::State)?;
            let use_active =
                |_: &mut ucn_security::SecurityOwner<'g, S, R>, _: &mut CP, _: &mut CB| Ok(next);
            self.maintain(
                RoutedOriginHandoff::new(predecessor, use_active),
                facade,
                now,
            )?;
            s.phase = Phase::Final;
            if s.config.initiator {
                s.tx.len = 0;
                s.release_lane(&mut self.origin_reauth_lease);
            }
            return Ok(Some(next));
        }

        if matches!(
            s.phase,
            Phase::WaitChallenge
                | Phase::WaitResponse
                | Phase::WaitAccept
                | Phase::SendAccept
                | Phase::Final
        ) && now < s.deadline
            && now >= s.tx.due
            && s.tx.len != 0
        {
            if s.attempts >= s.config.max_attempts {
                if s.recovery.is_some() && s.phase != Phase::Final {
                    s.phase = Phase::Failed;
                    s.reason = Some(Error::Exhausted);
                    if let Some(handle) = s.active {
                        self.io.security.fence(handle)?;
                        self.io.security.retire_fenced(handle)?;
                        s.active = None;
                    }
                    s.release_lane(&mut self.origin_reauth_lease);
                    return Err(Error::Exhausted);
                }
                return Ok(s.installed());
            }
            let fragment = s.tx.fragment(s.record.ok_or(Error::State)?.transaction)?;
            match self.node.send_origin_reauth_fragment(
                s.parents.as_ref().ok_or(Error::State)?,
                fragment,
                self.io.identity,
                self.io.security,
                self.io.capabilities,
                self.io.adapter,
                self.io.crypto,
                self.io.counters,
                self.io.scratch,
                s.deadline,
                now,
            ) {
                Ok(()) => {
                    s.tx.pending = true;
                    s.attempts += 1;
                }
                Err(Error::NoSpace | Error::NotFound) => {}
                Err(error) => return Err(error),
            }
        }
        Ok(s.installed())
    }
}
