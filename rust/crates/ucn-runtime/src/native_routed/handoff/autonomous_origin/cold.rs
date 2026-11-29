//! Cold recovery's separate Foundation lane and proof-first publication.
use super::{
    AclRule, CallbackClaim, CallbackGate, CodecWorkspace, CryptoProvider, CurrentFacts,
    DatagramOutcome, DomainKey, DomainKind, DurabilityBase, Error, HandshakeCandidate,
    HandshakeProof, ORIGIN_REAUTH_RECOVERY_RECORD_BYTES, ORIGIN_REAUTH_RECOVERY_SIGN_BYTES,
    OriginReauthRecord, OriginReauthRecoveryPlan, OriginReauthRecoveryRecord, PeerReauthProvider,
    PeerTxDriver, PersistenceHandle, PersistenceOwner, PersistenceProvider, Phase, RequestState,
    Result, RoutedCounterBank, RoutedOriginControlRoute, Rx, SESSION_RECORD_BYTES, SecurityOwner,
    SessionHandle, Tx,
};
use crate::{NativeRoutedResources, RoutedNode};
use ucn_identity::BindingHandle;
use ucn_native::SecurityMinimum;
use ucn_persistence::{DomainState, DomainView, PersistenceRequest, RecordMeta, body_digest};
use ucn_security::{AccessDirection, SecurityLevel};
use ucn_security::{ORIGIN_COLD_EVIDENCE_BYTES, ORIGIN_COLD_EVIDENCE_SCHEMA, OriginColdEvidence};
use ucn_types::ServiceId;

pub(super) struct EvidenceWrite {
    holder: PersistenceHandle,
    domain: DomainKey,
    body: OriginColdEvidence,
    digest: [u8; 16],
    generation: u64,
    transaction: u64,
    runtime: u32,
    caller: u16,
    instance: u16,
    continuation: u32,
}

const EVIDENCE_BYTES_U32: u32 = 368;

#[derive(Clone, Copy)]
pub(super) struct EvidenceContext {
    pub(super) runtime: u32,
    pub(super) caller: u16,
    pub(super) deadline: u64,
    pub(super) continuation: u32,
}

fn evidence_view<const D: usize, const Q: usize, const Z: usize>(
    persistence: &PersistenceOwner<'_, D, Q, Z>,
    domain: DomainKey,
) -> Result<DomainView> {
    let view = persistence.domain_get(domain)?;
    if domain.kind != DomainKind::ProductConfig
        || view.state != DomainState::Ready
        || view.domain_generation == 0
        || view.schema_id != ORIGIN_COLD_EVIDENCE_SCHEMA
        || view.schema_version != 1
        || (view.record_generation != 0
            && (view.body_bytes != EVIDENCE_BYTES_U32
                || view.current_operation_kind != ORIGIN_COLD_EVIDENCE_SCHEMA))
    {
        return Err(Error::Config);
    }
    Ok(view)
}

fn read_prepared<const D: usize, const Q: usize, const Z: usize>(
    persistence: &PersistenceOwner<'_, D, Q, Z>,
    domain: DomainKey,
    bytes: &mut [u8; ORIGIN_COLD_EVIDENCE_BYTES],
    codec: &mut CodecWorkspace,
) -> Result<OriginColdEvidence> {
    let view = evidence_view(persistence, domain)?;
    if view.pending
        || view.record_generation != 1
        || view.foundation_transaction_id != 1
        || persistence.copy_body(view.domain, bytes)? != ORIGIN_COLD_EVIDENCE_BYTES
    {
        return Err(Error::Replay);
    }
    if body_digest(
        &RecordMeta {
            domain: view.domain,
            record_generation: view.record_generation,
            transaction_id: view.foundation_transaction_id,
            body_bytes: view.body_bytes,
            schema_id: view.schema_id,
            schema_version: view.schema_version,
            operation_kind: view.current_operation_kind,
            body_digest: [0; 16],
        },
        bytes,
        codec,
    )? != view.body_digest
    {
        return Err(Error::Security);
    }
    OriginColdEvidence::decode(bytes)
}

impl EvidenceWrite {
    pub(super) fn submit<const D: usize, const Q: usize, const Z: usize>(
        persistence: &mut PersistenceOwner<'_, D, Q, Z>,
        ctx: EvidenceContext,
        domain: DomainKey,
        body: &OriginColdEvidence,
        now: u64,
        codec: &mut CodecWorkspace,
    ) -> Result<Self> {
        let view = evidence_view(persistence, domain)?;
        let previous = u64::from(body.consumed_transaction().is_some());
        if view.pending
            || view.record_generation != previous
            || view.foundation_transaction_id != previous
        {
            return Err(Error::State);
        }
        let generation = view
            .record_generation
            .checked_add(1)
            .ok_or(Error::Exhausted)?;
        let transaction = view
            .foundation_transaction_id
            .checked_add(1)
            .ok_or(Error::Exhausted)?;
        let digest = body_digest(
            &RecordMeta {
                domain,
                record_generation: generation,
                transaction_id: transaction,
                body_bytes: EVIDENCE_BYTES_U32,
                schema_id: ORIGIN_COLD_EVIDENCE_SCHEMA,
                schema_version: 1,
                operation_kind: ORIGIN_COLD_EVIDENCE_SCHEMA,
                body_digest: [0; 16],
            },
            body.as_bytes(),
            codec,
        )?;
        let request = PersistenceRequest {
            runtime_instance: ctx.runtime,
            caller_owner_instance: ctx.caller,
            domain,
            domain_generation: view.domain_generation,
            schema_id: ORIGIN_COLD_EVIDENCE_SCHEMA,
            schema_version: 1,
            operation_kind: ORIGIN_COLD_EVIDENCE_SCHEMA,
            canonical_body: body.as_bytes(),
            foundation_transaction_id: transaction,
            expected_record_generation: view.record_generation,
            expected_body_digest: view.body_digest,
            absolute_deadline_us: ctx.deadline,
            volatile_continuation: ctx.continuation,
            business_transition_digest: u64::from_be_bytes(
                digest[..8].try_into().map_err(|_| Error::State)?,
            ),
        };
        let holder = persistence.submit(&request, now)?;
        Ok(Self {
            holder,
            domain,
            body: body.clone(),
            digest,
            generation,
            transaction,
            runtime: request.runtime_instance,
            caller: request.caller_owner_instance,
            instance: view.domain_generation,
            continuation: request.volatile_continuation,
        })
    }

    // Outer errors retain the holder. Inner errors describe a verified, retired terminal request.
    pub(super) fn drive<const D: usize, const Q: usize, const Z: usize>(
        &self,
        persistence: &mut PersistenceOwner<'_, D, Q, Z>,
        io: &mut impl PersistenceProvider,
        now: u64,
    ) -> Result<Option<Result<()>>> {
        if matches!(
            persistence.request_get(self.holder)?.state,
            RequestState::InProgress | RequestState::Queued
        ) {
            persistence.step(io, now, 1)?;
        }
        let request = persistence.request_get(self.holder)?;
        match request.state {
            RequestState::ProofReady => {
                let checked = self.verify(persistence);
                persistence.proof_retire(self.holder)?;
                Ok(Some(checked))
            }
            RequestState::Failed => {
                persistence.failed_retire(self.holder)?;
                Ok(Some(Err(request.terminal_error.unwrap_or(Error::State))))
            }
            _ => Ok(None),
        }
    }

    fn verify<const D: usize, const Q: usize, const Z: usize>(
        &self,
        persistence: &PersistenceOwner<'_, D, Q, Z>,
    ) -> Result<()> {
        let proof = persistence.proof_get(self.holder)?;
        let view = evidence_view(persistence, self.domain)?;
        let mut readback = [0; ORIGIN_COLD_EVIDENCE_BYTES];
        if proof.domain() != self.domain
            || proof.runtime_instance() != self.runtime
            || proof.caller_owner_instance() != self.caller
            || proof.domain_generation() != self.instance
            || proof.volatile_continuation() != self.continuation
            || proof.operation_kind() != ORIGIN_COLD_EVIDENCE_SCHEMA
            || proof.record_generation() != self.generation
            || proof.witness_generation() != self.generation
            || proof.foundation_transaction_id() != self.transaction
            || proof.body_bytes() != EVIDENCE_BYTES_U32
            || proof.body_digest() != self.digest
            || proof.active_slot() != view.active_slot
            || view.domain_generation != self.instance
            || view.record_generation != self.generation
            || view.foundation_transaction_id != self.transaction
            || view.body_digest != self.digest
            || persistence.copy_body(self.domain, &mut readback)? != ORIGIN_COLD_EVIDENCE_BYTES
            || &readback != self.body.as_bytes()
        {
            return Err(Error::Security);
        }
        Ok(())
    }
}

/// Product-fixed startup recovery policy: no old `SessionHandle` is accepted.
#[derive(Clone, Copy)]
pub struct RoutedOriginColdConfig {
    /// Newly authenticated local and peer Binding handles, in original V1 order.
    pub identity_parents: [BindingHandle; 2],
    /// Existing local Origin `SecurityHighWater` domain, restored by Foundation.
    pub session_domain: DomainKey,
    /// Independently restored `ProductConfig` evidence domain.
    pub evidence_domain: DomainKey,
    /// Strictly newer independent V2 transaction.
    pub transaction: u64,
    /// Fresh local nonce, distinct from the persisted V1 initiator nonce.
    pub nonce: u64,
    /// Fixed local recovery window, anchored at construction.
    pub timeout_us: u64,
    /// Agreed original Session duration; never use an old local expiry.
    pub session_lifetime_us: u64,
    /// Minimum interval between complete-round retransmissions.
    pub retry_us: u64,
    /// Fixed transaction-wide cap on admitted physical control jobs.
    pub max_attempts: u16,
    /// Exact signature size, fixed between 16 and 64 bytes.
    pub proof_bytes: u8,
}

const COLD_SERVICES: usize = 8;

/// Exact immutable service scope that a recovered Session must authorize.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct RoutedOriginColdService {
    /// Native data service; never the recovery carrier service.
    pub service: ServiceId,
    /// Require an inbound authorization for registration.
    pub inbound: bool,
    /// Require an outbound authorization for registration.
    pub outbound: bool,
    /// Minimum application protection after recovery, independent of the control carrier.
    pub minimum: SecurityMinimum,
}

/// Separate startup coordinator, with no application Root or old Origin session.
pub struct RoutedOriginColdRecovery {
    config: RoutedOriginColdConfig,
    services: [Option<RoutedOriginColdService>; COLD_SERVICES],
    renewed_h1: Option<crate::RoutedColdH1Permit>,
    start: u64,
    deadline: u64,
    now: u64,
    owner: Option<(usize, usize)>,
    parents: Option<crate::route_runtime::OriginControlParents>,
    base: Option<DurabilityBase>,
    record: Option<OriginReauthRecoveryRecord>,
    phase: Phase,
    error: Option<Error>,
    write: Option<EvidenceWrite>,
    evidence_verified: bool,
    evidence_view: Option<DomainView>,
    session: Option<(SessionHandle, PersistenceHandle)>,
    facts: Option<CurrentFacts>,
    attempts: u16,
    crypto_spent: u32,
    claim: u32,
    session_body: [u8; SESSION_RECORD_BYTES],
    evidence_body: [u8; ORIGIN_COLD_EVIDENCE_BYTES],
    signed: [u8; ORIGIN_REAUTH_RECOVERY_SIGN_BYTES],
    proofs: [u8; 128],
    digest: ucn_digest::DigestWorkspace,
    codec: CodecWorkspace,
    tx: Tx,
    rx: Rx,
}

impl RoutedOriginColdRecovery {
    /// Freeze a fixed set of bidirectional authenticated services on a pre-established
    /// trusted H1 bearer; use `new_with_renewed_neighbor` after silent restart.
    /// # Errors
    /// Wrong domain kind, duplicate/oversized Service set, zero, or time overflow rejects.
    pub fn new(config: RoutedOriginColdConfig, services: &[ServiceId], now: u64) -> Result<Self> {
        Self::from_service_iter(
            config,
            services.iter().map(|service| RoutedOriginColdService {
                service: *service,
                inbound: true,
                outbound: true,
                minimum: SecurityMinimum::OriginAuth,
            }),
            now,
        )
    }

    /// Freeze bidirectional services and the exact silently reauthenticated H1 neighbour
    /// before the first Origin visit. An unrelated healthy sibling cannot satisfy the gate.
    /// # Errors
    /// Invalid local policy, time or Service requirements rejects.
    pub fn new_with_renewed_neighbor(
        config: RoutedOriginColdConfig,
        services: &[ServiceId],
        expected_hop: BindingHandle,
        permit: crate::RoutedColdH1Permit,
        now: u64,
    ) -> Result<Self> {
        let mut result = Self::new(config, services, now)?;
        result.require_renewed_neighbor(expected_hop, permit)?;
        Ok(result)
    }

    /// Freeze exact directions and protection requirements for a fixed service set.
    /// # Errors
    /// Wrong domain kind, duplicate/out-of-scope services or time overflow rejects.
    pub fn with_services(
        config: RoutedOriginColdConfig,
        services: &[RoutedOriginColdService],
        now: u64,
    ) -> Result<Self> {
        Self::from_service_iter(config, services.iter().copied(), now)
    }

    fn from_service_iter(
        config: RoutedOriginColdConfig,
        services: impl ExactSizeIterator<Item = RoutedOriginColdService>,
        now: u64,
    ) -> Result<Self> {
        let bound = config
            .timeout_us
            .checked_add(config.retry_us)
            .ok_or(Error::Exhausted)?;
        if config.session_domain.kind != DomainKind::SecurityHighWater
            || config.evidence_domain.kind != DomainKind::ProductConfig
            || config.session_domain.id == config.evidence_domain.id
            || config.transaction == 0
            || config.nonce == 0
            || now == 0
            || config.timeout_us == 0
            || config.retry_us == 0
            || config.retry_us >= config.timeout_us
            || config.session_lifetime_us <= bound
            || config.session_lifetime_us > i64::MAX as u64
            || !(16..=16383).contains(&config.max_attempts)
            || !(16..=64).contains(&config.proof_bytes)
            || services.len() == 0
            || services.len() > COLD_SERVICES
        {
            return Err(Error::Config);
        }
        DomainKey::new(config.session_domain.kind, config.session_domain.id)?;
        DomainKey::new(config.evidence_domain.kind, config.evidence_domain.id)?;
        now.checked_add(config.session_lifetime_us)
            .ok_or(Error::Exhausted)?;
        let mut needs: [Option<RoutedOriginColdService>; COLD_SERVICES] = [None; COLD_SERVICES];
        for (index, service) in services.enumerate() {
            if (!service.inbound && !service.outbound)
                || needs[..index]
                    .iter()
                    .flatten()
                    .any(|entry| entry.service == service.service)
            {
                return Err(Error::Config);
            }
            needs[index] = Some(service);
        }
        Ok(Self {
            config,
            services: needs,
            renewed_h1: None,
            start: now,
            deadline: now.checked_add(config.timeout_us).ok_or(Error::Exhausted)?,
            now,
            owner: None,
            parents: None,
            base: None,
            record: None,
            phase: Phase::Idle,
            error: None,
            write: None,
            evidence_verified: false,
            evidence_view: None,
            session: None,
            facts: None,
            attempts: 0,
            crypto_spent: 0,
            claim: 1,
            session_body: [0; SESSION_RECORD_BYTES],
            evidence_body: [0; ORIGIN_COLD_EVIDENCE_BYTES],
            signed: [0; ORIGIN_REAUTH_RECOVERY_SIGN_BYTES],
            proofs: [0; 128],
            digest: ucn_digest::DigestWorkspace::new(),
            codec: CodecWorkspace::new(),
            tx: Tx::EMPTY,
            rx: Rx::EMPTY,
        })
    }

    /// Pin this Origin startup to the exact freshly authenticated H1 neighbour.
    /// # Errors
    /// A proof for another configured peer, a repeated pin, or invocation after the first visit rejects.
    pub fn require_renewed_neighbor(
        &mut self,
        expected_hop: BindingHandle,
        permit: crate::RoutedColdH1Permit,
    ) -> Result<()> {
        if self.owner.is_some() || self.renewed_h1.is_some() {
            return Err(Error::State);
        }
        if permit.parents != [self.config.identity_parents[0], expected_hop] {
            return Err(Error::Security);
        }
        self.renewed_h1 = Some(permit);
        Ok(())
    }

    fn facts(&self, now: u64) -> Result<CurrentFacts> {
        Ok(CurrentFacts {
            now_us: now,
            ..self.facts.ok_or(Error::State)?
        })
    }

    fn reserve(&mut self, owner: u32) -> Result<CallbackClaim> {
        if self.crypto_spent >= u32::from(self.config.max_attempts) * 4 {
            return Err(Error::Exhausted);
        }
        self.crypto_spent += 1;
        let claim = CallbackClaim::new(owner, self.claim, 1, 0x0521)?;
        self.claim = self.claim.checked_add(1).ok_or(Error::Exhausted)?;
        Ok(claim)
    }

    fn sign(
        &mut self,
        record: OriginReauthRecoveryRecord,
        gate: &CallbackGate,
        owner: u32,
        signer: &mut impl PeerReauthProvider,
        now: u64,
    ) -> Result<()> {
        let base = ORIGIN_REAUTH_RECOVERY_RECORD_BYTES;
        let n = usize::from(self.config.proof_bytes);
        record.signing_message(&mut self.signed)?;
        record.encode(&mut self.tx.bytes[..base])?;
        let lease = gate.try_enter(self.reserve(owner)?)?;
        let result = signer.sign_reauth(
            record.record.initiator.principal,
            &self.signed,
            &mut self.tx.bytes[base + 1..],
        );
        gate.leave(lease)?;
        if result? != n {
            return Err(Error::Security);
        }
        if record.record.stage == 2 {
            self.proofs[n..2 * n].copy_from_slice(&self.tx.bytes[base + 1..base + 1 + n]);
        }
        self.tx.bytes[base] = self.config.proof_bytes;
        self.tx.len = base + 1 + n;
        self.tx.stage = record.record.stage;
        self.tx.index = 0;
        self.tx.due = now;
        self.tx.whole_sent = false;
        self.record = Some(record);
        Ok(())
    }

    fn verify_incoming(
        &mut self,
        stage: u8,
        gate: &CallbackGate,
        owner: u32,
        signer: &mut impl PeerReauthProvider,
    ) -> Result<OriginReauthRecoveryRecord> {
        self.rx.mask = 0;
        let base = ORIGIN_REAUTH_RECOVERY_RECORD_BYTES;
        let n = usize::from(self.config.proof_bytes);
        if self.rx.bytes[base] != self.config.proof_bytes {
            return Err(Error::Malformed);
        }
        let next = OriginReauthRecoveryRecord::decode(&self.rx.bytes[..base])?;
        let old = self.record.ok_or(Error::State)?;
        let evidence = OriginColdEvidence::decode(&self.evidence_body)?;
        let v1 = evidence.response()?;
        let prior = OriginReauthRecoveryRecord {
            record: OriginReauthRecord {
                stage,
                responder_nonce: if stage == 1 {
                    next.record.responder_nonce
                } else {
                    old.record.responder_nonce
                },
                ..old.record
            },
            responder_session: v1.previous_session,
            responder_origin_key_generation: v1.previous_origin_key_generation,
            responder_transcript_digest: v1.previous_transcript_digest,
        };
        if prior != next || (stage == 1 && next.record.responder_nonce == v1.responder_nonce) {
            return Err(Error::Replay);
        }
        next.signing_message(&mut self.signed)?;
        let lease = gate.try_enter(self.reserve(owner)?)?;
        let proof = &self.rx.bytes[base + 1..base + 1 + n];
        let verified = signer.verify_reauth(prior.record.responder.principal, &self.signed, proof);
        gate.leave(lease)?;
        verified?;
        if stage == 1 {
            self.proofs[..n].copy_from_slice(proof);
        }
        Ok(next)
    }

    fn base<const MD: usize, const MQ: usize, const MZ: usize>(
        &mut self,
        persistence: &PersistenceOwner<'_, MD, MQ, MZ>,
        runtime: u32,
        caller: u16,
    ) -> Result<DurabilityBase> {
        let view = persistence.domain_get(self.config.session_domain)?;
        let n = persistence.copy_body(view.domain, &mut self.session_body)?;
        DurabilityBase::from_view(
            runtime,
            caller,
            view,
            &self.session_body[..n],
            self.deadline,
            2,
            &mut self.codec,
        )
    }

    fn prepare_consume<
        const MD: usize,
        const MQ: usize,
        const MZ: usize,
        const S: usize,
        const R: usize,
    >(
        &mut self,
        persistence: &mut PersistenceOwner<'_, MD, MQ, MZ>,
        security: &mut SecurityOwner<'_, S, R>,
        signer: &mut impl PeerReauthProvider,
        route: RoutedOriginControlRoute,
        now: u64,
    ) -> Result<()> {
        let parents = self.parents.as_ref().ok_or(Error::State)?;
        let whole = self
            .deadline
            .checked_add(self.config.retry_us)
            .ok_or(Error::Exhausted)?;
        if whole >= parents.deadline()
            || self
                .services
                .iter()
                .flatten()
                .any(|rule| rule.service == route.service)
        {
            return Err(Error::Policy);
        }
        let authority = parents.authority_epoch();
        let evidence = read_prepared(
            persistence,
            self.config.evidence_domain,
            &mut self.evidence_body,
            &mut self.codec,
        )?;
        let binding = evidence.binding();
        if evidence.consumed_transaction().is_some()
            || binding.authority_principal != authority.authority_principal.bytes()
            || binding.authority_generation != authority.authority_generation.get()
            || evidence.hello_proof().len() != usize::from(self.config.proof_bytes)
        {
            return Err(Error::Security);
        }
        let old = evidence.response()?;
        if [old.initiator, old.responder] != route.pair
            || old.service != route.service
            || old.session_max_duration_us != self.config.session_lifetime_us
            || [old.initiator_nonce, old.responder_nonce].contains(&self.config.nonce)
            || self.config.transaction <= old.transaction
        {
            return Err(Error::Security);
        }
        let base = self.base(
            persistence,
            security.runtime_instance(),
            security.persistence_caller_instance(),
        )?;
        let (_, high) =
            security.verify_cold_origin_history(signer, &evidence, &base, &mut self.digest)?;
        let hello = OriginReauthRecoveryRecord {
            record: OriginReauthRecord {
                stage: 0,
                previous_session: high.session_generation.get(),
                previous_origin_key_generation: high.origin_tx.key_generation,
                previous_transcript_digest: high.transcript_digest,
                next_session: high.session_generation.checked_next()?.get(),
                next_origin_key_generation: high
                    .origin_tx
                    .key_generation
                    .checked_add(1)
                    .ok_or(Error::Exhausted)?,
                transaction: self.config.transaction,
                initiator_nonce: self.config.nonce,
                responder_nonce: 0,
                ..old
            },
            responder_session: 0,
            responder_origin_key_generation: 0,
            responder_transcript_digest: [0; 32],
        };
        hello.validate()?;
        let consume = evidence.consume(self.config.transaction)?;
        let ctx = EvidenceContext {
            runtime: base.runtime_instance,
            caller: base.caller_owner_instance,
            deadline: base.absolute_deadline_us,
            continuation: base.volatile_continuation,
        };
        let write = EvidenceWrite::submit(
            persistence,
            ctx,
            self.config.evidence_domain,
            &consume,
            now,
            &mut self.codec,
        )?;
        self.write = Some(write);
        self.evidence_body.copy_from_slice(consume.as_bytes());
        self.base = Some(base);
        self.record = Some(hello);
        self.facts = Some(CurrentFacts {
            local: high.local,
            peer: high.peer,
            link_generation: high.link_generation,
            policy_generation: high.policy_generation,
            now_us: now,
        });
        self.phase = Phase::Evidence;
        Ok(())
    }

    fn prepare_session<
        'g,
        const MD: usize,
        const MQ: usize,
        const MZ: usize,
        const S: usize,
        const R: usize,
    >(
        &mut self,
        persistence: &mut PersistenceOwner<'_, MD, MQ, MZ>,
        security: &mut SecurityOwner<'g, S, R>,
        crypto: &mut impl CryptoProvider,
        signer: &mut impl PeerReauthProvider,
        configure_acl: impl FnOnce(&HandshakeCandidate) -> Result<&'g [AclRule]>,
        now: u64,
    ) -> Result<()> {
        let runtime = security.runtime_instance();
        let base = self.base(persistence, runtime, security.persistence_caller_instance())?;
        if self.base != Some(base) || !self.evidence_verified {
            return Err(Error::Replay);
        }
        let evidence = OriginColdEvidence::decode(&self.evidence_body)?;
        let plan = OriginReauthRecoveryPlan {
            record: self.record.ok_or(Error::State)?,
            initiator: true,
            started_us: self.start,
            parent_deadline_us: self.parents.as_ref().ok_or(Error::State)?.deadline(),
        };
        let candidate = plan.candidate(
            base.previous_session().ok_or(Error::Replay)?,
            &mut self.digest,
        )?;
        let gate = security.callback_gate();
        let lease = gate.try_enter(self.reserve(runtime)?)?;
        let configured = configure_acl(&candidate);
        gate.leave(lease)?;
        let acl = configured?;
        for service in self.services.iter().flatten() {
            if service.minimum == SecurityMinimum::Encrypted
                && candidate.origin_level != SecurityLevel::Confidential
            {
                return Err(Error::Security);
            }
            for (needed, direction) in [
                (service.inbound, AccessDirection::Inbound),
                (service.outbound, AccessDirection::Outbound),
            ] {
                if needed
                    && !acl.iter().any(|rule| {
                        rule.peer_principal == candidate.peer.principal
                            && rule.peer_binding_generation == candidate.peer.generation
                            && rule.context_fingerprint == candidate.origin_fingerprint
                            && rule.service == service.service
                            && rule.protocol_opcode == 0
                            && rule.direction == direction
                    })
                {
                    return Err(Error::Access);
                }
            }
        }
        let n = 2 * usize::from(self.config.proof_bytes);
        let (handle, requirement) = security.prepare_cold_origin_recovery_session(
            crypto,
            signer,
            plan,
            HandshakeProof {
                bytes: &self.proofs[..n],
            },
            base,
            self.facts(now)?,
            &evidence,
            &mut self.digest,
        )?;
        match security
            .bind_session_acl(handle, acl)
            .and_then(|()| persistence.submit(&requirement.persistence_request(), now))
        {
            Ok(holder) => {
                self.session = Some((handle, holder));
                self.phase = Phase::Persisting;
                security.bind_persistence(handle, holder)
            }
            Err(e) => {
                security.fence(handle)?;
                security.retire_fenced(handle)?;
                Err(e)
            }
        }
    }

    /// Advance one bounded startup-maintenance visit around the existing normal routed step.
    /// The result is deliberately withheld until both the real Session Proof and authenticated
    /// ACCEPT are current. Only a returned handle may be assembled into application endpoints.
    /// The successful handle is returned once; subsequent valid visits return `Ok(None)`.
    ///
    /// # Errors
    /// Missing, stale or mismatched evidence, failed authentication, timeout, storage, or parent
    /// invalidation fails closed. Keep driving an in-flight failure until its holders retire.
    #[allow(clippy::too_many_arguments, clippy::too_many_lines)]
    pub fn drive<
        'g,
        DR: PeerTxDriver,
        CP: CryptoProvider,
        CB: RoutedCounterBank,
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
    >(
        &mut self,
        node: &mut RoutedNode<'g, P, C, Q, A, E, B, D, V, RR, SS>,
        io: &mut NativeRoutedResources<'_, 'g, '_, DR, CP, CB, N, S, R, K, L, T, X, B, W>,
        persistence: &mut PersistenceOwner<'_, MD, MQ, MZ>,
        store: &mut impl PersistenceProvider,
        signer: &mut impl PeerReauthProvider,
        configure_acl: impl FnOnce(&HandshakeCandidate) -> Result<&'g [AclRule]>,
        now: u64,
    ) -> Result<Option<SessionHandle>> {
        let key = (
            core::ptr::from_ref(&*node).addr(),
            core::ptr::from_ref(&*persistence).addr(),
        );
        if now < self.now || self.owner.is_some_and(|k| k != key) {
            return Err(Error::State);
        }
        self.owner = Some(key);
        self.now = now;
        if self.phase == Phase::Final {
            return Ok(None);
        }
        if self.tx.pending {
            let Some(outcome) = node.retire_origin_reauth_fragment()? else {
                return Ok(None);
            };
            self.tx.pending = false;
            if outcome == DatagramOutcome::LocalSuccess {
                self.tx.index += 1;
                if usize::from(self.tx.index) * 64 >= self.tx.len {
                    self.tx.whole_sent = true;
                }
            } else {
                self.tx.index = u8::try_from(self.tx.len.div_ceil(64)).map_err(|_| Error::State)?;
            }
            if usize::from(self.tx.index) * 64 >= self.tx.len {
                self.tx.index = 0;
                self.tx.due = now
                    .checked_add(self.config.retry_us)
                    .ok_or(Error::Exhausted)?;
            }
        }
        if now >= self.deadline {
            self.error.get_or_insert(Error::Timeout);
        }
        if let Some(parents) = &self.parents {
            if let Err(err) = parents.check(io.identity, now) {
                self.error.get_or_insert(err);
            }
        }
        if let Some(expected) = self.evidence_view {
            if evidence_view(persistence, self.config.evidence_domain) != Ok(expected) {
                self.error.get_or_insert(Error::Security);
            }
        }
        if self.phase != Phase::Idle && self.renewed_h1.is_some() {
            if let Err(error) = node.cold_origin_carrier_ready(
                self.renewed_h1,
                io.identity,
                io.security,
                io.capabilities,
                io.adapter,
                now,
            ) {
                self.error.get_or_insert(error);
            }
        }
        let gate = io.security.callback_gate();
        let runtime = io.security.runtime_instance();
        if let Some(write) = self.write.as_ref() {
            let Some(result) = write.drive(persistence, store, now)? else {
                return Ok(None);
            };
            self.write = None;
            if let Err(error) = result {
                self.error.get_or_insert(error);
            }
            if self.error.is_none() {
                let result = (|| {
                    let base = self.base(
                        persistence,
                        runtime,
                        io.security.persistence_caller_instance(),
                    )?;
                    if self.base != Some(base) {
                        return Err(Error::Replay);
                    }
                    self.evidence_view =
                        Some(evidence_view(persistence, self.config.evidence_domain)?);
                    self.sign(self.record.ok_or(Error::State)?, gate, runtime, signer, now)?;
                    self.evidence_verified = true;
                    self.phase = Phase::WaitChallenge;
                    Ok(())
                })();
                if let Err(error) = result {
                    self.error = Some(error);
                }
            }
        }
        if let Some((handle, holder)) = self.session {
            let view = persistence.request_get(holder)?;
            match view.state {
                RequestState::Queued | RequestState::InProgress => {
                    persistence.step(store, now, 1)?;
                    return Ok(None);
                }
                RequestState::Failed => {
                    persistence.failed_retire(holder)?;
                    io.security.fence(handle)?;
                    io.security.retire_fenced(handle)?;
                    self.session = None;
                    self.error
                        .get_or_insert(view.terminal_error.unwrap_or(Error::State));
                }
                RequestState::ProofReady if self.error.is_some() => {
                    persistence.proof_retire(holder)?;
                    io.security.fence(handle)?;
                    io.security.retire_fenced(handle)?;
                    self.session = None;
                }
                RequestState::ProofReady if self.phase == Phase::Persisting => {
                    self.phase = Phase::WaitAccept;
                }
                RequestState::ProofReady => {}
            }
        }
        if let Some(error) = self.error {
            self.phase = Phase::Failed;
            return Err(error);
        }
        let route = node.registered_origin_reauth_route().ok_or(Error::Policy)?;
        if self.phase == Phase::Idle {
            let init = (|| {
                node.cold_origin_carrier_ready(
                    self.renewed_h1,
                    io.identity,
                    io.security,
                    io.capabilities,
                    io.adapter,
                    now,
                )?;
                self.parents = Some(node.capture_cold_origin_control_parents(
                    self.config.identity_parents,
                    io.identity,
                    now,
                )?);
                self.prepare_consume(persistence, io.security, signer, route, now)
            })();
            if let Err(error) = init {
                self.phase = Phase::Failed;
                self.error = Some(error);
                return Err(error);
            }
            return Ok(None);
        }
        if let Some(incoming) = node.take_origin_reauth_fragment() {
            let f = incoming.decode()?;
            let expected = if self.phase == Phase::WaitChallenge {
                1
            } else {
                3
            };
            if f.stage == expected
                && f.transaction == self.config.transaction
                && usize::from(f.total_bytes)
                    == ORIGIN_REAUTH_RECOVERY_RECORD_BYTES
                        + 1
                        + usize::from(self.config.proof_bytes)
                && incoming.source == route.pair[1]
                && incoming.destination == route.pair[0]
                && now < incoming.deadline
                && self.rx.insert(f, now, self.deadline).unwrap_or(false)
            {
                if let Ok(mut r) = self.verify_incoming(expected, gate, runtime, signer) {
                    if expected == 1 {
                        r.record.stage = 2;
                        let prepared = self.sign(r, gate, runtime, signer, now).and_then(|()| {
                            self.prepare_session(
                                persistence,
                                io.security,
                                io.crypto,
                                signer,
                                configure_acl,
                                now,
                            )
                        });
                        if let Err(error) = prepared {
                            self.error = Some(error);
                            if self.session.is_none() {
                                self.phase = Phase::Failed;
                                return Err(error);
                            }
                        }
                        return Ok(None);
                    }
                    let (handle, holder) = self.session.ok_or(Error::State)?;
                    let activated = io.security.activate(
                        handle,
                        holder,
                        persistence.proof_get(holder)?,
                        self.facts(now)?,
                    );
                    if let Err(error) = activated {
                        self.error = Some(error);
                        return Ok(None);
                    }
                    persistence.proof_retire(holder)?;
                    self.session = None;
                    self.phase = Phase::Final;
                    return Ok(Some(handle));
                }
            }
        }
        if matches!(self.phase, Phase::WaitChallenge | Phase::WaitAccept) && now >= self.tx.due {
            if self.attempts >= self.config.max_attempts {
                self.error = Some(Error::Exhausted);
                return Ok(None);
            }
            match node.send_origin_reauth_fragment(
                self.parents.as_ref().ok_or(Error::State)?,
                self.tx.fragment(self.config.transaction)?,
                io.identity,
                io.security,
                io.capabilities,
                io.adapter,
                io.crypto,
                io.counters,
                io.scratch,
                self.deadline,
                now,
            ) {
                Ok(()) => {
                    self.tx.pending = true;
                    self.attempts += 1;
                }
                Err(Error::NoSpace | Error::NotFound) => {}
                Err(error) => self.error = Some(error),
            }
        }
        Ok(None)
    }
}
