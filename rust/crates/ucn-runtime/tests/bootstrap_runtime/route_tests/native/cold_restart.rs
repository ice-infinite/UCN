//! Host restart: only the two recovered media domains and provisioned product inputs cross boot.
use super::*;
use ucn_runtime::{
    RoutedOriginColdConfig, RoutedOriginColdRecovery, RoutedOriginControlPolicy,
    RoutedOriginControlRoute,
};
#[path = "cold_restart_h1.rs"]
mod h1;

#[allow(clippy::too_many_lines, reason = "complete split/restart observation")]
pub(super) fn exercise(
    peer: &mut MeshPeer,
    media: &mut MeshMedia,
    domain: DomainKey,
    now: u64,
    missing: bool,
    old_frames: &[Vec<u8>; 2],
    old_response: &[Vec<u8>; 3],
) {
    if missing {
        *media.select(COLD_EVIDENCE_DOMAIN) = flash::Flash::new(COLD_EVIDENCE_DOMAIN);
    }
    let gate = ProviderGate::new();
    let mut persistence = open_mesh_store(&gate, media, now);
    check_session(&persistence, domain, 2);
    let armed = peer.run('s', now, &[]);
    assert_eq!(armed.h1_publication, Some((1, 0)));
    assert!(
        armed.frames.is_empty(),
        "arm is passive; only actual Wake starts Hello"
    );
    let node = rust_cold_fixture(now + 1);
    assert!(
        node.peers[0].is_none(),
        "no prior Origin may be active at boot"
    );
    let (ingress, link) = (node.ingress, node.link);
    let proof = Box::leak(Box::new(test_cipher::FixtureOriginProof::new(None)));
    let mut signer = MeshOriginSigner(proof);
    let outbox = Box::leak(Box::new(RefCell::new(Vec::new())));
    let mut driver = MediaDriver {
        sent: outbox,
        backpressure: Box::leak(Box::new(Cell::new(0))),
        reply_probe: None,
    };
    let mut crypto = test_cipher::TestCrypto::new(candidates(2)[0])
        .with_origin_reauth_proof(Some(proof))
        .with_c_fixture_tag();
    let mut scratch = SecurityPacketWorkspace::<320>::new();
    let (start, permit, mut routed) = h1::exchange(
        peer,
        node,
        &mut persistence,
        media,
        &mut signer,
        &mut crypto,
        &mut driver,
        outbox,
        &mut scratch,
        now + 4,
    );
    route_rule(&mut routed);
    let neighbor = permit.peer();
    let hop_fingerprint = node
        .security
        .context_fingerprints(neighbor.session, neighbor.facts)
        .unwrap()
        .1;
    let services = [ServiceId::new(0x40).unwrap(), ServiceId::new(0x41).unwrap()];
    let config = RoutedOriginColdConfig {
        identity_parents: [node.bindings[2], node.bindings[0]],
        session_domain: domain,
        evidence_domain: COLD_EVIDENCE_DOMAIN,
        transaction: 84,
        nonce: 0x1122_7654,
        timeout_us: 400,
        session_lifetime_us: 1200,
        retry_us: 16,
        max_attempts: 40,
        proof_bytes: 16,
    };
    assert!(
        matches!(
            RoutedOriginColdRecovery::new_with_renewed_neighbor(
                config,
                &services,
                node.bindings[0],
                permit,
                start,
            ),
            Err(Error::Security)
        ),
        "wrong expected neighbour must not authorize use of the H1 permit"
    );
    let mut cold = RoutedOriginColdRecovery::new_with_renewed_neighbor(
        config,
        &services,
        node.bindings[1],
        permit,
        start,
    )
    .unwrap();
    let mut active = None;
    let mut queue = VecDeque::new();
    let mut seen_hello = false;
    let mut retired_flight_parts = 0;
    let mut emitted = [0; 4];
    let mut relayed = [0; 4];
    let mut c_result = None;
    let mut traffic = [Vec::new(), Vec::new()];
    {
        let mut io = NativeRoutedResources {
            identity: &node.identity,
            security: &mut node.security,
            capabilities: &mut node.caps,
            adapter: &mut node.adapter,
            crypto: &mut crypto,
            counters: &mut node.counters,
            driver: &mut driver,
            scratch: &mut scratch,
        };
        for tick in start..start + 400 {
            match cold.drive(
                &mut routed,
                &mut io,
                &mut persistence,
                media,
                &mut signer,
                |candidate| Ok(make_acl(candidate, services)),
                tick,
            ) {
                Ok(Some(session)) => {
                    assert!(!missing && seen_hello);
                    assert_eq!(retired_flight_parts, old_response.len());
                    assert_eq!(
                        cold.drive(
                            &mut routed,
                            &mut io,
                            &mut persistence,
                            media,
                            &mut signer,
                            |_| panic!("a finished cold handoff cannot publish another handle"),
                            tick,
                        ),
                        Ok(None)
                    );
                    active = Some((tick, session));
                    break;
                }
                Ok(None) => {}
                Err(error) if missing => {
                    assert!(matches!(
                        error,
                        Error::Security | Error::NotFound | Error::State | Error::Replay
                    ));
                    assert!(!seen_hello && outbox.borrow().is_empty());
                    check_session(&persistence, domain, 2);
                    let survivor = peer.run('s', tick, &[]);
                    assert_eq!(
                        (survivor.durable_generation, survivor.delivered),
                        (Some(1), 1)
                    );
                    return;
                }
                Err(error) => panic!(
                    "Rust cold recovery failed at {tick}: {error:?}, sent={emitted:?}, returned={relayed:?}, C={c_result:?}"
                ),
            }
            routed
                .step(
                    io.identity,
                    io.security,
                    io.capabilities,
                    io.adapter,
                    io.crypto,
                    io.counters,
                    io.driver,
                    io.scratch,
                    tick,
                    48,
                )
                .unwrap();
            for (_, frame) in &*outbox.borrow() {
                traffic[0].push((frame[0], frame.len(), frame.get(27..29).map(<[u8]>::to_vec)));
                if let Some((stage, _, _, _)) = routed_reauth_piece(frame) {
                    emitted[usize::from(stage)] += 1;
                }
                if matches!(routed_reauth_piece(frame), Some((0, _, 4, 84))) {
                    let mut record = [0; 368];
                    assert_eq!(
                        persistence
                            .copy_body(COLD_EVIDENCE_DOMAIN, &mut record)
                            .unwrap(),
                        368
                    );
                    assert_eq!(record[5], 2, "first Hello must follow durable consumption");
                    seen_hello = true;
                }
            }
            send_outbox(peer, outbox, tick);
            let row = peer.run('s', tick, &[]);
            c_result = row.reauth_step;
            for frame in row.frames {
                traffic[1].push((frame[0], frame.len(), frame.get(27..29).map(<[u8]>::to_vec)));
                if let Some((stage, _, _, _)) = routed_reauth_piece(&frame) {
                    relayed[usize::from(stage)] += 1;
                }
                queue.push_back(frame);
            }
            if seen_hello && retired_flight_parts < old_response.len() {
                let old = &old_response[retired_flight_parts];
                assert!(matches!(routed_reauth_piece(old), Some((2, _, 3, 83))));
                // Replay the complete old signed flight under the current
                // H1, independent of the rejected old Hop context.
                let mut packet = [0; 127];
                let (_, hop) = io.counters.counters(neighbor.session).unwrap();
                let size = io
                    .security
                    .wrap_c1_origin_reauth_hop(
                        io.crypto,
                        neighbor.session,
                        CurrentFacts {
                            now_us: tick,
                            ..neighbor.facts
                        },
                        AccessRequest {
                            session: neighbor.session,
                            context_fingerprint: hop_fingerprint,
                            service: ServiceId::new(0x43).unwrap(),
                            protocol_opcode: 0x19,
                            direction: AccessDirection::Outbound,
                        },
                        &old[..old.len() - 16],
                        hop,
                        io.scratch,
                        &mut packet,
                    )
                    .unwrap();
                assert!(peer.run('r', tick, &packet[..size]).frames.is_empty());
                retired_flight_parts += 1;
            }
            receive_one(ingress, link, &mut queue, tick);
        }
    }
    let (tick, session) = active.unwrap_or_else(||
        panic!("no recovered Rust Origin: traffic={traffic:?}, sent={emitted:?}, returned={relayed:?}, C={c_result:?}"));
    let candidate = check_session(&persistence, domain, 3);
    node.peers[0] = Some(JournalPeer {
        session,
        link,
        fingerprint: candidate.origin_fingerprint,
        facts: CurrentFacts {
            local: candidate.local,
            peer: candidate.peer,
            link_generation: candidate.link_generation,
            policy_generation: candidate.policy_generation,
            now_us: tick,
        },
    });
    node.counters
        .0
        .push((session, Counter(1), Hop(1), OriginCounter(1)));
    let ((mut fresh, received, sent, _), _, _) = native_root_fixture_with_at(
        node,
        false,
        0,
        None,
        Some(0),
        Some(([0x19; 32], 4)),
        route_rule,
        Some(proof),
        Some(routed),
        tick,
        tick,
    );
    let publisher = fresh.commands().publisher(1).unwrap();
    for frame in old_frames {
        // The original on-wire packet still carries the retired H1 tag/counter.
        // The fixture's 'o' only changes the carrier, exercising Origin rejection separately.
        queue.push_back(frame.clone());
        queue.extend(peer.run('o', tick, frame).frames);
    }
    let (mut c_sent, mut rust_sent) = (false, false);
    let mut tail = None;
    let mut kinds = [[0; 2]; 2];
    for cursor in (tick + 1)..(tick + 450) {
        fresh.step(cursor, 48).unwrap();
        fresh.dispatch(cursor, 8).unwrap();
        if cursor < tick + 24 {
            assert!(
                received.0.borrow().is_empty(),
                "old Origin crossed the new Hop"
            );
        } else if !rust_sent {
            rust_sent = fresh
                .commands()
                .publish(publisher, &[0x22, 6, 7, 8])
                .is_ok();
        }
        let publish = !c_sent && cursor >= tick + 24;
        let row = peer.run(if publish { 'p' } else { 's' }, cursor, &[]);
        if publish && row.result == 0 {
            c_sent = true;
        }
        for frame in row.frames {
            check_ordinary(&frame);
            if frame[0] == 0x61 && routed_reauth_piece(&frame).is_none() {
                kinds[0][usize::from(frame.len() == 101)] += 1;
            }
            queue.push_back(frame);
        }
        for (_, frame) in &*sent.borrow() {
            if frame[0] == 0x61 && routed_reauth_piece(frame).is_none() {
                kinds[1][usize::from(frame.len() == 101)] += 1;
            }
        }
        tail = Some((
            row.delivered,
            row.result,
            row.phase,
            row.installed_generation,
            row.reauth_step,
        ));
        send_outbox(peer, sent, cursor);
        receive_one(ingress, link, &mut queue, cursor);
        if row.delivered == 2 && received.0.borrow().len() == 1 {
            assert!(c_sent && rust_sent);
            assert_eq!(
                (row.installed_generation, row.durable_generation),
                (Some(3), Some(2))
            );
            return;
        }
    }
    panic!(
        "Cold Rust post-recovery publish C={c_sent}, Rust={rust_sent}, C state={tail:?}, Rust delivered={}, data/match={kinds:?}, install_at={tick}",
        received.0.borrow().len()
    );
}

fn route_rule(route: &mut MeshRouted) {
    route
        .register_origin_reauth_route(RoutedOriginControlRoute {
            service: ServiceId::new(0x43).unwrap(),
            pair: [fixed_binding(2), fixed_binding(0)],
            policy: RoutedOriginControlPolicy::AllowSignedPlaintext,
        })
        .unwrap();
}
fn make_acl(candidate: &HandshakeCandidate, services: [ServiceId; 2]) -> &'static [AclRule] {
    Box::leak(Box::new(core::array::from_fn::<_, 4, _>(|index| AclRule {
        peer_principal: candidate.peer.principal,
        peer_binding_generation: candidate.peer.generation,
        context_fingerprint: candidate.origin_fingerprint,
        service: services[index / 2],
        protocol_opcode: 0,
        direction: [AccessDirection::Inbound, AccessDirection::Outbound][index % 2],
    })))
}
fn check_session(store: &Store<'_>, domain: DomainKey, generation: u32) -> HandshakeCandidate {
    assert_eq!(
        store.domain_get(domain).unwrap().record_generation,
        u64::from(generation)
    );
    let mut bytes = [0; 192];
    let n = store.copy_body(domain, &mut bytes).unwrap();
    let (_, _, candidate) = ucn_security::decode_session_record(&bytes[..n]).unwrap();
    assert_eq!(candidate.session_generation.get(), generation);
    assert_eq!(
        (
            candidate.origin_tx.key_generation,
            candidate.origin_rx.key_generation
        ),
        (generation, generation)
    );
    candidate
}
fn check_ordinary(frame: &[u8]) {
    if frame[0] == 0x61 && routed_reauth_piece(frame).is_none() {
        assert!(matches!(frame.len(), 49 | 101), "ordinary Wire size drift");
    }
}
fn send_outbox(peer: &mut MeshPeer, outbox: &Outbox, now: u64) {
    for (locator, frame) in core::mem::take(&mut *outbox.borrow_mut()) {
        assert_eq!(locator, 101);
        check_ordinary(&frame);
        assert!(peer.run('r', now, &frame).frames.is_empty());
    }
}
fn receive_one(ingress: &MeshIngress, link: LinkHandle, queue: &mut VecDeque<Vec<u8>>, now: u64) {
    if let Some(frame) = queue.pop_front() {
        ingress
            .rx_publish(
                link,
                &frame,
                RxMeta {
                    timestamp_us: now,
                    sender_discriminator: 101,
                },
            )
            .unwrap();
    }
}
