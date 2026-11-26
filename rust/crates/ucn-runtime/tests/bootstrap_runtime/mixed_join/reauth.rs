//! Only opaque local Owners and raw cross-language fragments are used.
use super::*;

pub(super) struct Signer;
impl Signer {
    fn sign(principal: [u8; 16], message: &[u8]) -> Result<[u8; 32]> {
        let key = match principal {
            DEVICE => 0x91,
            AUTHORITY => 0xa7,
            _ => return Err(Error::Security),
        };
        if message.len() != REAUTH_SIGN_DOMAIN.len() + REAUTH_RECORD_BYTES
            || !message.starts_with(REAUTH_SIGN_DOMAIN)
        {
            return Err(Error::Malformed);
        }
        PeerReauthRecord::decode(&message[REAUTH_SIGN_DOMAIN.len()..])?;
        Ok(mac(key, message))
    }
}
impl PeerReauthProvider for Signer {
    fn sign_reauth(
        &mut self,
        principal: [u8; 16],
        message: &[u8],
        out: &mut [u8],
    ) -> Result<usize> {
        out.copy_from_slice(&Self::sign(principal, message)?);
        Ok(32)
    }
    fn verify_reauth(&mut self, principal: [u8; 16], message: &[u8], proof: &[u8]) -> Result<()> {
        if Self::sign(principal, message)? != proof {
            return Err(Error::Security);
        }
        Ok(())
    }
}

pub(in super::super) fn reauth_bundle(record: PeerReauthRecord) -> Result<[u8; 64]> {
    let mut output = [0; 64];
    let mut msg = [0; REAUTH_SIGN_DOMAIN.len() + REAUTH_RECORD_BYTES];
    msg[..REAUTH_SIGN_DOMAIN.len()].copy_from_slice(REAUTH_SIGN_DOMAIN);
    for (stage, principal) in [
        (1, record.responder.principal),
        (2, record.initiator.principal),
    ] {
        PeerReauthRecord { stage, ..record }.encode(&mut msg[REAUTH_SIGN_DOMAIN.len()..])?;
        let offset = usize::from(stage - 1) * 32;
        output[offset..offset + 32].copy_from_slice(&Signer::sign(principal, &msg)?);
    }
    Ok(output)
}

struct CStep {
    generation: u64,
    witness: u64,
    session: u32,
    profile: Option<ProfileSelect>,
    frame: Vec<u8>,
}
fn step(c: &mut CPeer, now: u64, outgoing: Option<&[u8]>) -> CStep {
    c.send(now, outgoing);
    let line = c.line();
    let f: Vec<_> = line.split_whitespace().collect();
    assert_eq!(f.len(), 9, "{line}");
    assert_eq!(f[0], "AUTH");
    assert_eq!(f[4..7], ["STEP", "0", "0"], "t={now}: {line}");
    CStep {
        generation: f[1].parse().unwrap(),
        witness: f[2].parse().unwrap(),
        session: f[3].parse().unwrap(),
        profile: (f[7] != "-").then(|| decode_profile_select(&unhex(f[7])).unwrap()),
        frame: decode_carrier_hex(f[8]),
    }
}

pub(super) fn base(store: &MediaOwner<'_>, now: u64) -> DurabilityBase {
    let mut raw = [0; flash::BODY];
    let n = store.copy_body(SESSION, &mut raw).unwrap();
    DurabilityBase::from_view(
        1,
        22,
        store.domain_get(SESSION).unwrap(),
        &raw[..n],
        now + 100_000,
        8,
        &mut CodecWorkspace::new(),
    )
    .unwrap()
}

pub(super) fn command(c: &mut CPeer, verb: char, now: u64, response: &str) {
    writeln!(c.input, "{verb} {now}").unwrap();
    c.input.flush().unwrap();
    assert_eq!(c.line().trim(), response);
}

#[derive(Clone, Copy)]
struct Attempt {
    begin: u64,
    transaction: u64,
    cut_response: bool,
    expected_session: u32,
    local_history: u64,
    c_history: u64,
}

#[allow(clippy::too_many_arguments, clippy::too_many_lines)]
pub(super) fn exercise<'gate>(
    c: &mut CPeer,
    config: BootstrapConfig<'gate>,
    identity: &IdentityOwner<'_, 2>,
    parents: [BindingHandle; 2],
    store: &mut MediaOwner<'_>,
    flash: &mut Media,
    security: &mut SecurityOwner<'gate, 2, 8>,
    ingress: &Ingress<FRAME>,
    adapter: &mut Adapter<'_, FRAME>,
    driver: &mut Driver,
    crypto: &mut MixedCrypto,
    initiator: bool,
    mtu: u16,
    begin: u64,
    rules: &'gate [std::cell::OnceCell<Vec<AclRule>>; 3],
    split: bool,
    predecessor: &[Vec<u8>; 2],
) {
    command(c, 'R', begin, "REAUTH");
    let first = Attempt {
        begin,
        transaction: 101,
        cut_response: split,
        expected_session: 2,
        local_history: 1,
        c_history: 1,
    };
    let cut_at = attempt(
        c,
        config,
        identity,
        parents,
        store,
        flash,
        security,
        ingress,
        adapter,
        driver,
        crypto,
        initiator,
        mtu,
        first,
        &rules[0],
        predecessor,
    );
    if let Some(mut now) = cut_at {
        assert!(split);
        for (n, rules) in [(1, &rules[1]), (2, &rules[2])] {
            let local_history = if initiator { 1 + n } else { 1 };
            let c_history = if initiator { 1 } else { 1 + n };
            command(c, 'S', now, "RELOADED");
            let begin = now + 1;
            let resumed = Attempt {
                begin,
                transaction: 101 + n,
                cut_response: n == 1,
                expected_session: u32::try_from(2 + n).unwrap(),
                local_history,
                c_history,
            };
            // New Foundation, same raw slots and witness. Live Identity is
            // separately owned; this does not restore an expired lease.
            let mut result = None;
            recover(flash, |reloaded, raw| {
                assert_eq!(
                    base(reloaded, begin)
                        .previous_session()
                        .unwrap()
                        .session_generation
                        .get(),
                    u32::try_from(local_history).unwrap()
                );
                command(c, 'N', begin, "REAUTH");
                result = attempt(
                    c,
                    config,
                    identity,
                    parents,
                    reloaded,
                    raw,
                    security,
                    ingress,
                    adapter,
                    driver,
                    crypto,
                    initiator,
                    mtu,
                    resumed,
                    rules,
                    predecessor,
                );
            });
            if resumed.cut_response {
                now = result.expect("second split must also stop cleanly");
            } else {
                assert!(result.is_none());
            }
        }
    } else {
        assert!(!split);
    }
}

#[allow(clippy::too_many_arguments, clippy::too_many_lines)]
fn attempt<'gate>(
    c: &mut CPeer,
    config: BootstrapConfig<'gate>,
    identity: &IdentityOwner<'_, 2>,
    parents: [BindingHandle; 2],
    store: &mut MediaOwner<'_>,
    flash: &mut Media,
    security: &mut SecurityOwner<'gate, 2, 8>,
    ingress: &Ingress<FRAME>,
    adapter: &mut Adapter<'_, FRAME>,
    driver: &mut Driver,
    crypto: &mut MixedCrypto,
    initiator: bool,
    mtu: u16,
    case: Attempt,
    rules: &'gate std::cell::OnceCell<Vec<AclRule>>,
    predecessor: &[Vec<u8>; 2],
) -> Option<u64> {
    let begin = case.begin;
    assert_eq!(flash.slots[2].witness, case.local_history);
    assert_eq!(
        store.domain_get(SESSION).unwrap().record_generation,
        case.local_history
    );
    let config = BootstrapConfig {
        owner: 30,
        lifetime_us: 100_000,
        retry_us: 100,
        max_attempts: 200,
        ..config
    };
    let policy = PeerReauthPolicy {
        initiator,
        nonce: (if initiator { 0x4321 } else { 0x8765 }) + case.transaction,
        transaction: if initiator { case.transaction } else { 0 },
        peer_discriminator: 77,
        proof_bytes: 32,
        generation: 1,
        session_lifetime_us: 1_000_000,
    };
    let service = ServiceId::new(1).unwrap();
    let mut root = PeerReauthRuntime::new(
        config,
        policy,
        adapter,
        identity,
        parents[0],
        parents[1],
        security,
        base(store, begin),
        begin,
    )
    .unwrap();
    adapter.try_set_rx_enabled(true).unwrap();
    root.enable_capability(ReauthCapabilityConfig {
        owner: 52,
        local: capability_join::record(config.link.instance_generation(), u32::from(mtu)),
        requirements: capability_join::requirements(),
        service,
        lifetime_us: 100_000,
        retry_us: 1000,
        max_attempts: 64,
        capability_lease_us: 100_000,
        discovery_lease_us: 100_000,
    })
    .unwrap();
    let mut signer = Signer;
    if initiator {
        root.start(adapter, &mut signer, begin).unwrap();
    }
    let mut counter = Counter(1);
    let mut hop = Hop(1);
    let mut scratch = SecurityPacketWorkspace::<192>::new();
    let mut outgoing = None;
    let mut dropped = 0;
    for now in begin..begin + 5000 {
        let is_response = |f: &[u8]| f.get(27..29) == Some(&[0, 18]);
        let mut delivered = outgoing.as_deref();
        if case.cut_response && delivered.is_some_and(is_response) {
            dropped += 1;
            delivered = None;
        }
        let from_c = step(c, now, delivered);
        let incoming_cut = case.cut_response && is_response(&from_c.frame);
        if incoming_cut {
            dropped += 1;
        }
        if !from_c.frame.is_empty() && !incoming_cut {
            publish(ingress, config.link, &from_c.frame, now, 77);
            let previous = (root.phase(), root.record());
            let result = root.receive_with_capability(
                adapter,
                security,
                &mut signer,
                crypto,
                &mut scratch,
                now,
            );
            if case.cut_response
                && previous.0 == PeerReauthPhase::AwaitAccept
                && from_c.frame[27..29] == [0, 17]
                && result == Err(Error::State)
            {
                assert_eq!((root.phase(), root.record()), previous);
            } else {
                assert!(
                    result.is_ok(),
                    "t={now} {:?} opcode {:?}: {result:?}",
                    root.phase(),
                    &from_c.frame[27..29]
                );
            }
        }
        root.retire_with_capability(adapter, driver, now).unwrap();
        if root.phase() == PeerReauthPhase::AwaitDurability {
            let parent_deadline = parents
                .iter()
                .map(|h| identity.binding_get(*h, now).unwrap().local_deadline_us())
                .chain([identity.authority_view(now).unwrap().deadline()])
                .min()
                .unwrap();
            let record = root.record();
            let (initiator_history, responder_history) = if initiator {
                (case.local_history, case.c_history)
            } else {
                (case.c_history, case.local_history)
            };
            assert_eq!(u64::from(record.previous_session), initiator_history);
            assert_eq!(
                u64::from(record.responder_history.session),
                responder_history
            );
            assert_eq!(record.next_session, case.expected_session);
            // The JOIN fixture starts independent Session/Origin/Hop counters at 1/4/2.
            assert_eq!(record.origin_generation, case.expected_session + 3);
            assert_eq!(record.hop_generation, case.expected_session + 1);
            crypto.expected = record
                .candidate(initiator, 1, begin, parent_deadline)
                .unwrap();
            crypto.reauth = Some(record);
            let acl = rules.get_or_init(|| auth_acl(crypto.expected, service));
            assert_eq!(
                root.bind_pending_session_acl(security, acl),
                Err(Error::State)
            );
            root.persist(adapter, security, crypto, &mut signer, store, now)
                .unwrap();
            assert!(
                !root
                    .finish_durability(adapter, security, store, now)
                    .unwrap()
            );
            assert!(root.session(adapter, security, now).is_err());
            root.bind_pending_session_acl(security, acl).unwrap();
            assert_eq!(
                root.bind_pending_session_acl(security, acl),
                Err(Error::State)
            );
            drive_media(store, flash, now);
            assert!(
                root.finish_durability(adapter, security, store, now)
                    .unwrap()
            );
            assert_eq!(
                root.bind_pending_session_acl(security, acl),
                Err(Error::State)
            );
        }
        if case.cut_response && dropped >= 8 {
            assert_eq!(
                root.phase(),
                if initiator {
                    PeerReauthPhase::AwaitAccept
                } else {
                    PeerReauthPhase::AwaitResponse
                }
            );
            assert_eq!(
                flash.slots[2].witness,
                case.local_history + u64::from(initiator)
            );
            assert_eq!(from_c.generation, case.c_history + u64::from(!initiator));
            assert_eq!(from_c.generation, from_c.witness);
            assert!(from_c.profile.is_none() && from_c.session == 0);
            assert!(root.session(adapter, security, now).is_err());
            assert!(root.selected_capability(adapter, security, now).is_err());
            assert_eq!(
                root.retire_stopped_session(adapter, security),
                Err(Error::State)
            );
            root.stop(adapter, security).unwrap();
            root.retire_stopped_durability(store).unwrap();
            for _ in 0..3 {
                root.retire_with_capability(adapter, driver, now).unwrap();
            }
            assert!(root.quiescent(adapter));
            assert!(root.session(adapter, security, now).is_err());
            assert_eq!(
                root.retire_stopped_session(adapter, security),
                Ok(initiator)
            );
            assert_eq!(root.retire_stopped_session(adapter, security), Ok(false));
            return Some(now);
        }
        if let (Some(profile), Ok(local)) = (
            from_c.profile,
            root.selected_capability(adapter, security, now),
        ) {
            if from_c.frame.is_empty() && adapter.tx_is_quiescent() {
                assert_eq!(profile, if initiator { local } else { local.reverse() });
                assert_eq!(
                    (from_c.generation, from_c.witness, from_c.session),
                    (
                        case.c_history + 1,
                        case.c_history + 1,
                        case.expected_session
                    )
                );
                assert_eq!(flash.slots[2].witness, case.local_history + 1);
                let peer = root.session(adapter, security, now).unwrap();
                assert_eq!(
                    security
                        .session_get(peer.session, peer.facts)
                        .unwrap()
                        .session_generation
                        .get(),
                    case.expected_session
                );
                bidirectional(
                    c,
                    ingress,
                    adapter,
                    driver,
                    security,
                    crypto,
                    &mut hop,
                    peer,
                    Some(predecessor),
                );
                return None;
            }
        }
        root.drive_with_capability(
            adapter,
            security,
            &mut signer,
            crypto,
            &mut counter,
            &mut hop,
            driver,
            &mut scratch,
            now,
        )
        .unwrap();
        outgoing = driver.frames.pop();
        assert!(driver.frames.is_empty());
        driver.tokens.clear();
    }
    panic!(
        "mixed Reauth stalled at {:?}/{:?}",
        root.phase(),
        root.capability_phase()
    );
}
