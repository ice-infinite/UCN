//! Host product trust and provisioning. Test credentials only.
use super::*;

pub(super) const AUTHORITY: [u8; 16] = [0x22; 16];
pub(super) const DEVICE: [u8; 16] = [0x44; 16];
const DIGEST: [u8; 16] = [0x33; 16];
pub(super) const TX: u64 = 0x1234;
const NONCE: u64 = 0x5678;
pub(super) const FRESH: u64 = 0x9abc;
pub(super) const POLICY: JoinSessionPolicy = JoinSessionPolicy {
    generation: 1,
    lifetime_us: 2_000_000,
};

pub(super) fn realm() -> RealmId {
    RealmId::new(42).unwrap()
}

// Host-only product proofs mirror native_join_fixture.c, not a protocol MAC.
pub(super) fn mac(key: u8, message: &[u8]) -> [u8; 32] {
    let mut bytes = vec![0x36; 64];
    bytes[..32].fill(0x36 ^ key);
    bytes.extend_from_slice(message);
    let inner = sha256(&bytes, &mut DigestWorkspace::new());
    bytes.resize(96, 0);
    bytes[..64].fill(0x5c);
    bytes[..32].fill(0x5c ^ key);
    bytes[64..].copy_from_slice(&inner);
    sha256(&bytes, &mut DigestWorkspace::new())
}

pub(super) fn signed(event: BootstrapEvent, t: &BootstrapTranscript) -> Evidence {
    use BootstrapEvent as Event;
    use BootstrapPhase as Phase;
    let phase = match event {
        Event::AuthorityProof => Phase::AuthorityVerified,
        Event::DeviceProof => Phase::DeviceVerified,
        Event::AddressOffer => Phase::AddressOffered,
        Event::DeviceCommit => Phase::DeviceCommitted,
        Event::FinalDurable => Phase::FinalDurable,
        _ => unreachable!(),
    };
    let mut bytes = [0; 1 + TRANSCRIPT_BYTES];
    bytes[0] = u8::try_from(event.opcode().unwrap()).unwrap();
    encode_transcript(t, phase, &mut bytes[1..]).unwrap();
    let key = if matches!(event, Event::DeviceProof | Event::DeviceCommit) {
        0x64
    } else {
        0xa7
    };
    Evidence::new(&mac(key, &bytes)).unwrap()
}

pub(super) fn authority_fields(mut t: BootstrapTranscript) -> BootstrapTranscript {
    let epoch = configured_authority();
    t.authority_principal = epoch.authority_principal.bytes();
    t.authority_generation = epoch.authority_generation.get();
    t.authority_nonce = 0x3132_3334_3536_3738;
    t.realm_id = epoch.realm.get();
    t.authority_address = 9;
    t.authority_binding_generation = 1;
    t.authority_lease_sequence = epoch.lease_sequence;
    t.authority_lease_duration_us = epoch.lease_duration_us;
    t.freshness_max_remaining_lease_us = 8_000_000;
    t.durable_fence_token = epoch.durable_fence_token;
    t.allocation_high_water_digest = epoch.allocation_high_water_digest;
    t.quorum_config_digest = epoch.quorum_config_digest;
    t.signer_set_digest = epoch.signer_set_digest;
    t.threshold_proof_digest = epoch.threshold_proof_digest;
    t.freshness_proof_transcript_hash = [6; 32];
    t.authority_signer_count = epoch.signer_count;
    t.authority_quorum_threshold = epoch.quorum_threshold;
    t
}

fn configured_authority() -> AuthorityEpoch {
    AuthorityEpoch {
        realm: realm(),
        authority_principal: Principal::new(AUTHORITY).unwrap(),
        authority_generation: AddressAuthorityGeneration::new(1).unwrap(),
        durable_fence_token: [1; 16],
        lease_sequence: 1,
        lease_duration_us: 8_000_000,
        allocation_high_water_digest: [2; 16],
        quorum_config_digest: [3; 32],
        signer_set_digest: [4; 32],
        threshold_proof_digest: [5; 32],
        signer_count: 3,
        quorum_threshold: 2,
    }
}

pub(super) fn device_fields(mut t: BootstrapTranscript) -> BootstrapTranscript {
    t.joining_device_principal = DEVICE;
    t.selected_hop_suite = 16;
    t.selected_hop_key_id = 1;
    t.selected_hop_key_generation = 2;
    t.selected_e2e_mode = 1;
    t.selected_e2e_suite = 1;
    t.selected_e2e_key_id = 3;
    t.selected_e2e_key_generation = 4;
    t.selected_session_generation = 1;
    t
}

pub(super) fn offer_fields(mut t: BootstrapTranscript) -> BootstrapTranscript {
    t.proposed_address = 10;
    t.address_binding_generation = 1;
    t.binding_lease_id = [0x55; 16];
    t.binding_lease_duration_us = 2_000_000;
    t.binding_mode = 1;
    t
}

pub(super) fn hello_mixed() -> Hello {
    Hello {
        flow: BootstrapFlow::Join,
        identity_digest: Principal::new(DIGEST).unwrap(),
        transaction_id: TX,
        device_nonce: NONCE,
    }
}

pub(super) struct Events;
impl CookieProvider for Events {
    fn issue_cookie(
        &mut self,
        hello: &Hello,
        link: LinkIdentity,
        bucket: u32,
        out: &mut [u8; 16],
    ) -> Result<u8> {
        let mut bytes = [0; 54];
        let mut hello_bytes = [0; 40];
        encode_hello(*hello, &mut hello_bytes)?;
        bytes[..40].copy_from_slice(&hello_bytes);
        bytes[40..42].copy_from_slice(&link.link_id.to_be_bytes());
        bytes[42..46].copy_from_slice(&link.link_generation.to_be_bytes());
        bytes[46..50].copy_from_slice(&bucket.to_be_bytes());
        bytes[50..].copy_from_slice(&realm().get().to_be_bytes());
        out[..4].copy_from_slice(&bucket.to_be_bytes());
        out[4..].copy_from_slice(&mac(0x91, &bytes)[..12]);
        Ok(16)
    }

    fn verify_cookie(&mut self, v: &HelloCookie, key: &AdmissionKey, now: u64) -> Result<()> {
        let hello = hello_mixed();
        let raw = v.cookie_evidence.bytes();
        if v.transaction_id != TX
            || v.identity_digest != hello.identity_digest
            || v.device_nonce != NONCE
            || raw.len() != 16
            || key.link.link_id != v.selected_link_instance_id
            || key.link.link_generation != v.selected_link_instance_generation
            || key.local_peer_discriminator != 77
        {
            return Err(Error::Security);
        }
        let bucket = u32::from_be_bytes(raw[..4].try_into().unwrap());
        let current = now / 1_000_000 + 1;
        if bucket == 0 || u64::from(bucket) > current || current - u64::from(bucket) > 1 {
            return Err(Error::Timeout);
        }
        let mut cookie = [0; 16];
        self.issue_cookie(&hello, key.link, bucket, &mut cookie)?;
        if raw != cookie {
            return Err(Error::Security);
        }
        let challenge = CookieChallenge {
            flow: BootstrapFlow::Join,
            transaction_id: TX,
            cookie_time_bucket: bucket,
            issuer_link_id: key.link.link_id,
            issuer_link_generation: key.link.link_generation,
            cookie_length: 16,
            cookie,
        };
        if bootstrap_prior_hash(
            hello,
            challenge,
            realm(),
            AddressWidth::A1,
            &mut DigestWorkspace::new(),
        )? != v.prior_messages_hash
        {
            return Err(Error::Security);
        }
        Ok(())
    }

    fn authorize_event(
        &mut self,
        event: BootstrapEvent,
        key: &AdmissionKey,
        t: &BootstrapTranscript,
        now: u64,
        proof: &Evidence,
    ) -> Result<()> {
        if now == 0
            || key.identity_digest.bytes() != DIGEST
            || key.transaction_id != TX
            || t.transaction_id != TX
            || t.authority_principal != AUTHORITY
            || (event != BootstrapEvent::AuthorityProof && t.joining_device_principal != DEVICE)
            || *proof != signed(event, t)
        {
            return Err(Error::Security);
        }
        Ok(())
    }
}

fn authority_epoch(t: &BootstrapTranscript) -> AuthorityEpoch {
    AuthorityEpoch {
        realm: realm(),
        ..epoch(t)
    }
}

pub(super) enum IdentityProofs<'a> {
    Provision,
    #[cfg(feature = "peer-reauth")]
    PinnedBinding(BindingCertificate),
    Transcript(&'a BootstrapTranscript),
}
impl IdentityVerifier for IdentityProofs<'_> {
    fn verify_authority_transition(&mut self, t: &AuthorityTransition, proof: &[u8]) -> Result<()> {
        let valid = match self {
            Self::Provision => {
                proof == b"host-provisioned-authority" && t.proposed == configured_authority()
            }
            #[cfg(feature = "peer-reauth")]
            Self::PinnedBinding(_) => false,
            Self::Transcript(transcript) => {
                proof == signed(BootstrapEvent::AuthorityProof, transcript).bytes()
                    && t.freshness.challenge_nonce == FRESH
                    && t.freshness.transaction_id == TX
                    && t.proposed == authority_epoch(transcript)
            }
        };
        if valid { Ok(()) } else { Err(Error::Security) }
    }

    fn verify_binding_issue(
        &mut self,
        a: &AuthorityEpoch,
        b: &BindingCertificate,
        f: &AuthorityFreshness,
        _: u64,
        _: u64,
        proof: &[u8],
    ) -> Result<()> {
        #[cfg(feature = "peer-reauth")]
        if let Self::PinnedBinding(pinned) = self {
            return if *a == configured_authority()
                && *b == *pinned
                && proof == b"host-provisioned-authority-binding"
                && f.challenge_nonce == 13
                && f.transaction_id == 14
            {
                Ok(())
            } else {
                Err(Error::Security)
            };
        }
        let Self::Transcript(transcript) = self else {
            return Err(Error::Security);
        };
        if *a == authority_epoch(transcript)
            && proof == signed(BootstrapEvent::AddressOffer, transcript).bytes()
            && b.binding.address.get() == 10
            && b.binding.principal.bytes() == DEVICE
            && b.binding.generation.get() == 1
            && b.lease_id == transcript.binding_lease_id
            && f.challenge_nonce == FRESH
            && f.transaction_id == TX
        {
            Ok(())
        } else {
            Err(Error::Security)
        }
    }
}

pub(super) fn provision_authority<const N: usize>(
    i: &mut IdentityOwner<'_, N>,
    p: &mut MediaOwner<'_>,
    flash: &mut Media,
) {
    let authority = Principal::new(AUTHORITY).unwrap();
    let handle = i.begin_authority_challenge(authority, 11, 12, 3).unwrap();
    let fresh = AuthorityFreshness {
        verifier_principal: authority,
        challenge_nonce: 11,
        transaction_id: 12,
        authority_lease_sequence: 1,
        max_remaining_lease_us: 8_000_000,
        binding_lease_id: [0; 16],
        binding_generation: 0,
        proof_transcript_hash: [6; 32],
    };
    let (slot, request) = i
        .prepare_authority(
            &mut IdentityProofs::Provision,
            handle,
            AuthorityTransitionKind::Initial,
            configured_authority(),
            fresh,
            IdentityProof {
                bytes: b"host-provisioned-authority",
            },
            ibase(p, AUTH, 1),
            3,
        )
        .unwrap();
    let pending = p.submit(&request.persistence_request(), 4).unwrap();
    i.bind_authority_persistence(slot, pending).unwrap();
    drive_media(p, flash, 5);
    i.activate_authority(slot, pending, p.proof_get(pending).unwrap(), 5)
        .unwrap();
    p.proof_retire(pending).unwrap();
}

// The already-known Authority address is a separate product-provisioned parent,
// never inferred from incoming Reauth. The device parent remains the JOIN result.
#[cfg(feature = "peer-reauth")]
pub(super) fn provision_authority_binding(
    i: &mut IdentityOwner<'_, 2>,
    p: &mut MediaOwner<'_>,
    flash: &mut Media,
    now: u64,
) -> BindingHandle {
    let epoch = configured_authority();
    let principal = epoch.authority_principal;
    let certificate = BindingCertificate {
        binding: IdentityBinding {
            realm: realm(),
            address_width: AddressWidth::A1,
            address: NodeAddress::new(9, AddressWidth::A1).unwrap(),
            generation: BindingGeneration::active(1).unwrap(),
            principal,
        },
        authority_principal: principal,
        authority_generation: epoch.authority_generation,
        lease_id: [0x55; 16],
        authority_lease_sequence: epoch.lease_sequence,
        lease_duration_us: epoch.lease_duration_us,
        mode: AddressMode::Leased,
    };
    let claim = i.begin_binding_challenge(principal, 13, 14, now).unwrap();
    let freshness = AuthorityFreshness {
        verifier_principal: principal,
        challenge_nonce: 13,
        transaction_id: 14,
        authority_lease_sequence: epoch.lease_sequence,
        max_remaining_lease_us: epoch.lease_duration_us,
        binding_lease_id: certificate.lease_id,
        binding_generation: 1,
        proof_transcript_hash: [7; 32],
    };
    let (slot, request) = i
        .prepare_binding(
            &mut IdentityProofs::PinnedBinding(certificate),
            claim,
            certificate,
            freshness,
            IdentityProof {
                bytes: b"host-provisioned-authority-binding",
            },
            ibase(p, BIND_REMOTE, 4),
            now,
        )
        .unwrap();
    let pending = p.submit(&request.persistence_request(), now).unwrap();
    i.bind_binding_persistence(slot, pending).unwrap();
    drive_media(p, flash, now);
    i.activate_binding(slot, pending, p.proof_get(pending).unwrap(), now)
        .unwrap();
    p.proof_retire(pending).unwrap();
    slot
}
