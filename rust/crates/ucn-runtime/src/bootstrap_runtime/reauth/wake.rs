//! Advisory signed C0 wake. It never authorizes H1, fences a peer or writes media.
use super::{Attachment, PeerReauthPhase, PeerReauthRuntime, WAKE_STAGE};
use ucn_adapter::AdapterOwner;
use ucn_security::{
    PeerReauthProvider, PeerRestartWake, RESTART_WAKE_BYTES, RESTART_WAKE_SIGN_DOMAIN,
    decode_peer_restart_wake_fragment,
};
use ucn_types::{
    AddressWidth, DeliveryGuarantee, Error, HeaderContract, HopProfile, InteractionRole,
    OriginSecurity, PayloadKind, ProtocolOpcode, Result, TrafficClass,
};
use ucn_wire::{C0Address, CommonHeader, decode_c0_o0_h0};

pub(crate) fn select_restart_reauth_prefix(prefix: &[u8], width: AddressWidth) -> bool {
    let needed = 25 + 2 * width.bytes();
    let Ok(header) = CommonHeader::decode(prefix) else {
        return false;
    };
    prefix.len() >= needed
        && header.contract == HeaderContract::C0
        && header.payload_kind == PayloadKind::Control
        && header.origin_security == OriginSecurity::O0
        && header.traffic_class == TrafficClass::Q2
        && header.hop_limit.get() == 1
        && header.delivery == DeliveryGuarantee::BestEffort
        && matches!(
            u16::from_be_bytes([prefix[needed - 2], prefix[needed - 1]]),
            0x10 | 0x11 | 0x12 | 0x14 | 0x1B
        )
}

impl<const B: usize> PeerReauthRuntime<'_, '_, B> {
    /// Transmit the only advisory Wake for a restarted fixed responder.
    /// # Errors
    /// Wrong role, duplicate start, stale parents or signature rejection fails closed.
    pub fn start_restart_wake<const L: usize, const T: usize, const X: usize>(
        &mut self,
        a: &AdapterOwner<'_, L, T, X, B>,
        provider: &mut impl PeerReauthProvider,
        nonce: u64,
        now: u64,
    ) -> Result<()> {
        self.current(a, now)?;
        if self.attachment != Attachment::Cold
            || self.policy.initiator
            || self.phase != PeerReauthPhase::AwaitHello
            || self.wake_nonce != 0
            || self.outgoing_stage.is_some()
            || nonce == self.policy.nonce
        {
            return Err(Error::State);
        }
        let wake = PeerRestartWake {
            realm: self.record.realm,
            sender: self.record.responder,
            receiver: self.record.initiator,
            link_id: self
                .io
                .config
                .link
                .slot()
                .checked_add(1)
                .ok_or(Error::Exhausted)?,
            link_generation: self.io.config.link.instance_generation(),
            nonce,
        };
        let mut message = [0u8; RESTART_WAKE_SIGN_DOMAIN.len() + RESTART_WAKE_BYTES];
        message[..RESTART_WAKE_SIGN_DOMAIN.len()].copy_from_slice(RESTART_WAKE_SIGN_DOMAIN);
        wake.encode(
            self.io.config.width,
            &mut message[RESTART_WAKE_SIGN_DOMAIN.len()..],
        )?;
        let size = self.policy.proof_bytes;
        let mut signature = [0u8; 64];
        let lease = self.callback()?;
        let result = provider.sign_reauth(wake.sender.principal, &message, &mut signature[..size]);
        self.io.config.gate.leave(lease)?;
        if result? != size {
            return Err(Error::Security);
        }
        self.outgoing[..RESTART_WAKE_BYTES]
            .copy_from_slice(&message[RESTART_WAKE_SIGN_DOMAIN.len()..]);
        self.outgoing[RESTART_WAKE_BYTES] = u8::try_from(size).map_err(|_| Error::Config)?;
        self.outgoing[RESTART_WAKE_BYTES + 1..RESTART_WAKE_BYTES + 1 + size]
            .copy_from_slice(&signature[..size]);
        self.wake_nonce = nonce;
        self.outgoing_stage = Some(WAKE_STAGE);
        self.due = now;
        self.io.now = now;
        Ok(())
    }

    pub(super) fn claim_live_reauth<const L: usize, const T: usize, const X: usize>(
        &mut self,
        adapter: &mut AdapterOwner<'_, L, T, X, B>,
        now: u64,
    ) -> Result<u32> {
        let width = self.io.config.width;
        let peer = (self.io.config.link, self.policy.peer_discriminator);
        let claim = adapter.rx_claim_prefix(&mut self.io.raw, |candidate, bytes| {
            candidate == peer && select_restart_reauth_prefix(bytes, width)
        })?;
        adapter.rx_retire(claim.token)?;
        if claim.meta.timestamp_us == 0 || claim.meta.timestamp_us > now {
            return Err(Error::Access);
        }
        self.io.raw_length = claim.frame_bytes;
        self.io.now = now;
        Ok(peer.1)
    }

    pub(super) fn receive_restart_wake(
        &mut self,
        peer: u32,
        provider: &mut impl PeerReauthProvider,
        now: u64,
    ) -> Result<bool> {
        if !matches!(self.attachment, Attachment::Live(_))
            || !self.policy.initiator
            || self.phase != PeerReauthPhase::Idle
            || self.wake_link.is_some()
            || peer != self.policy.peer_discriminator
            || now < self.next_admissible_wake
        {
            return Err(Error::Replay);
        }
        let frame = decode_c0_o0_h0(
            &self.io.raw[..self.io.raw_length],
            self.io.config.width,
            HopProfile::H0,
        )?;
        let [sender, receiver] = [self.record.responder, self.record.initiator];
        if frame.opcode != ProtocolOpcode::PeerRestartWake
            || frame.realm_id != self.record.realm
            || frame.source != C0Address::Bound(sender.address)
            || frame.destination != C0Address::Bound(receiver.address)
            || frame.source_binding_generation != sender.generation
            || frame.destination_binding_generation != receiver.generation
            || frame.common.interaction != InteractionRole::Request
            || !select_restart_reauth_prefix(
                &self.io.raw[..self.io.raw_length],
                self.io.config.width,
            )
        {
            return Err(Error::Security);
        }
        let f = decode_peer_restart_wake_fragment(frame.payload)?;
        let n = RESTART_WAKE_BYTES + 1 + self.policy.proof_bytes;
        if usize::from(f.total_bytes) != n
            || f.transaction != frame.transaction_id.get()
            || f.transaction == self.policy.nonce
        {
            return Err(Error::Security);
        }
        if f.index == 0 {
            if now >= self.wake_until {
                self.assembly_stage = None;
                self.assembly_next = 0;
            }
            if self.assembly_stage == Some(WAKE_STAGE) && self.assembly_next == 1 {
                return if self.assembly_transaction == f.transaction
                    && &self.assembly[..RESTART_WAKE_BYTES] == f.data
                {
                    Ok(false)
                } else {
                    Err(Error::Replay)
                };
            }
            self.assembly_stage = Some(WAKE_STAGE);
            self.assembly_transaction = f.transaction;
            self.assembly_next = 1;
            self.wake_until = now
                .saturating_add(self.io.config.retry_us)
                .min(self.deadline);
            self.assembly[..RESTART_WAKE_BYTES].copy_from_slice(f.data);
            return Ok(false);
        }
        if now >= self.wake_until
            || self.assembly_stage != Some(WAKE_STAGE)
            || self.assembly_next != 1
            || self.assembly_transaction != f.transaction
        {
            return Err(Error::Replay);
        }
        self.assembly_stage = None;
        self.assembly_next = 0;
        let wake =
            PeerRestartWake::decode(self.io.config.width, &self.assembly[..RESTART_WAKE_BYTES])?;
        if wake.nonce != f.transaction
            || wake.realm != self.record.realm
            || wake.sender != sender
            || wake.receiver != receiver
            || f.data[0] != u8::try_from(self.policy.proof_bytes).map_err(|_| Error::Config)?
        {
            return Err(Error::Security);
        }
        let mut message = [0u8; RESTART_WAKE_SIGN_DOMAIN.len() + RESTART_WAKE_BYTES];
        message[..RESTART_WAKE_SIGN_DOMAIN.len()].copy_from_slice(RESTART_WAKE_SIGN_DOMAIN);
        message[RESTART_WAKE_SIGN_DOMAIN.len()..]
            .copy_from_slice(&self.assembly[..RESTART_WAKE_BYTES]);
        let mut proof = [0u8; 64];
        proof[..self.policy.proof_bytes].copy_from_slice(&f.data[1..]);
        self.next_admissible_wake = now
            .saturating_add(self.io.config.retry_us)
            .min(self.deadline);
        let lease = self.callback()?;
        let result = provider.verify_reauth(
            sender.principal,
            &message,
            &proof[..self.policy.proof_bytes],
        );
        self.io.config.gate.leave(lease)?;
        result?;
        self.activate_from_verified_wake(provider, now, wake)
    }

    fn activate_from_verified_wake(
        &mut self,
        provider: &mut impl PeerReauthProvider,
        now: u64,
        wake: PeerRestartWake,
    ) -> Result<bool> {
        let was_passive = self.passive_until.is_some();
        if let Err(error) = self.begin_passive(provider, now, wake.nonce) {
            self.io.failed = true;
            return Err(error);
        }
        if let Err(error) = self.queue(provider, 0, now) {
            self.io.failed |= was_passive;
            return Err(error);
        }
        self.wake_link = Some((wake.link_id, wake.link_generation));
        self.phase = PeerReauthPhase::AwaitChallenge;
        Ok(true)
    }
}
