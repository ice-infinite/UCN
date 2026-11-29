use super::*;
use ucn_runtime::{RoutedOriginControl, RoutedOriginHandoff};

#[test]
fn native_m6_origin_handoff_does_not_claim_a_raw_only_group() {
    let [a, _, _] = permanent_nodes(false);
    let origin = a.peers[2].unwrap().session;
    let ((mut root, _, _, _), _, _) = native_root_with_peer_filter(a, false, 0, None, Some(2));
    assert_eq!(
        root.maintain(RoutedOriginControl::Fence(origin), 31),
        Err(Error::NotFound)
    );
}

#[cfg(feature = "peer-reauth")]
#[test]
fn native_origin_reauth_over_real_relay_retries_accept_and_preserves_roots() {
    run_routed_origin_reauth(false, false);
}

#[cfg(feature = "peer-reauth")]
#[test]
fn native_origin_v2_repairs_only_an_actual_split_in_the_same_roots() {
    run_routed_origin_reauth(true, false);
}

#[cfg(feature = "peer-reauth")]
#[test]
fn native_origin_v2_exhaustion_does_not_wait_out_deadline_or_publish() {
    run_routed_origin_reauth(true, true);
}

#[cfg(feature = "peer-reauth")]
#[test]
#[allow(clippy::too_many_lines)] // Open real media, isolate every well-formed adversarial record.
fn cold_origin_rejects_mismatched_or_consumed_durable_evidence_without_writes() {
    use ucn_persistence::PersistenceRequest;
    use ucn_runtime::{
        RoutedOriginColdConfig, RoutedOriginColdRecovery, RoutedOriginControlPolicy,
        RoutedOriginControlRoute,
    };
    use ucn_security::{
        OriginColdEvidence, OriginColdEvidenceBinding, OriginReauthRecord, OriginReauthSessionPlan,
        PeerReauthProvider,
    };
    struct NoCallbacks;
    impl PeerReauthProvider for NoCallbacks {
        fn sign_reauth(&mut self, _: [u8; 16], _: &[u8], _: &mut [u8]) -> Result<usize> {
            panic!("rejected startup must not sign")
        }
        fn verify_reauth(&mut self, _: [u8; 16], _: &[u8], _: &[u8]) -> Result<()> {
            panic!("wrong evidence tuple must be rejected before verifying")
        }
    }
    for case in [
        "generation",
        "transaction",
        "digest",
        "authority",
        "consumed",
        "old_peer_nonce",
    ] {
        with_store(|p, m| {
            let c = permanent_node_origin_fixture(2, false, 127, p, m, 1, true);
            let mut first = c1_path::endpoint_candidate(2, 0);
            first.transcript_digest = [0x55; 32];
            let original_handle = c.peers[0].unwrap().session;
            let domain = rules(&[first])[0].domain;
            let previous = p.domain_get(domain).unwrap();
            let service = ServiceId::new(0x43).unwrap();
            let old = OriginReauthRecord {
                stage: 2,
                width: AddressWidth::A1,
                realm: RealmId::new(1).unwrap(),
                service,
                origin_suite: first.origin_tx.suite as u8,
                origin_keys: [first.origin_tx.key_id.get(), first.origin_rx.key_id.get()],
                initiator: first.local,
                responder: first.peer,
                previous_session: 1,
                previous_origin_key_generation: 1,
                previous_transcript_digest: first.transcript_digest,
                next_session: 2,
                next_origin_key_generation: 2,
                transaction: 81,
                initiator_nonce: 31,
                responder_nonce: 32,
                session_max_duration_us: 1200,
            };
            let high = OriginReauthSessionPlan {
                record: old,
                initiator: true,
                started_us: 34,
                parent_deadline_us: 9000,
            }
            .candidate(first, &mut ucn_digest::DigestWorkspace::new())
            .unwrap();
            c.security.fence(original_handle).unwrap();
            c.security.retire_fenced(original_handle).unwrap();
            let high_handle = activate_at(&mut c.security, p, m, high, domain, 40);
            let published = p.domain_get(domain).unwrap();
            let a = c.identity.authority_view(40).unwrap().epoch();
            let mut b = OriginColdEvidenceBinding {
                session_domain_id: domain.id,
                record_generation: published.record_generation,
                foundation_transaction: published.foundation_transaction_id,
                session_body_digest: published.body_digest,
                previous_body_digest: previous.body_digest,
                authority_principal: a.authority_principal.bytes(),
                authority_generation: a.authority_generation.get(),
            };
            match case {
                "generation" => b.record_generation += 1,
                "transaction" => b.foundation_transaction += 1,
                "digest" => b.session_body_digest[0] ^= 1,
                "authority" => b.authority_generation += 1,
                _ => {}
            }
            let prepared = OriginColdEvidence::prepared(b, old, &[0x12; 16], &[0x34; 16]).unwrap();
            let put = |p: &mut Store<'_>, m: &mut MeshMedia, body: &OriginColdEvidence| {
                let view = p.domain_get(COLD_EVIDENCE_DOMAIN).unwrap();
                let h = p
                    .submit(
                        &PersistenceRequest {
                            runtime_instance: 1,
                            caller_owner_instance: 22,
                            domain_generation: view.domain_generation,
                            domain: view.domain,
                            foundation_transaction_id: view.foundation_transaction_id + 1,
                            expected_record_generation: view.record_generation,
                            absolute_deadline_us: 400,
                            expected_body_digest: view.body_digest,
                            business_transition_digest: 1,
                            canonical_body: body.as_bytes(),
                            schema_id: 0x0608,
                            schema_version: 1,
                            operation_kind: 0x0608,
                            volatile_continuation: 1,
                        },
                        45,
                    )
                    .unwrap();
                pump(p, m, 46);
                p.proof_get(h).unwrap();
                p.proof_retire(h).unwrap();
            };
            put(p, m, &prepared);
            if case == "consumed" {
                put(p, m, &prepared.consume(82).unwrap());
            }
            let gate = ProviderGate::new();
            let mut restarted = open_mesh_store(&gate, m, 60);
            // Isolated record validation: keep already authenticated H1 but load no
            // Origin. Mixed startup scenarios separately negotiate the new H1.
            c.security.fence(high_handle).unwrap();
            c.security.retire_fenced(high_handle).unwrap();
            c.peers[0] = None;
            with_store(|p, m| {
                let b = permanent_node_origin_fixture(1, false, 127, p, m, 1, true);
                advertise(b, c);
            });
            let boot = c;
            let now = 65;
            let mut router: MeshRouted = MeshRouted::new(
                route_config(332),
                boot.routes.config(),
                61,
                DatagramConfig {
                    lifetime_us: 1200,
                    max_hops: HopLimit::new(8).unwrap(),
                    required_capability_bits: 0,
                },
                boot.identity.callback_gate(),
            )
            .unwrap();
            router
                .register_origin_reauth_route(RoutedOriginControlRoute {
                    service,
                    pair: [first.local, first.peer],
                    policy: RoutedOriginControlPolicy::AllowSignedPlaintext,
                })
                .unwrap();
            let (hop, cap) = peer_reference(boot, 1, now);
            router
                .register_neighbor(
                    hop,
                    [boot.bindings[2], boot.bindings[1]],
                    &boot.identity,
                    &boot.security,
                    &boot.caps,
                    cap,
                    &boot.adapter,
                    1,
                    101,
                    now,
                )
                .unwrap();
            let mut scratch = SecurityPacketWorkspace::<320>::new();
            let mut ports = NativeRoutedResources {
                identity: &boot.identity,
                security: &mut boot.security,
                capabilities: &mut boot.caps,
                adapter: &mut boot.adapter,
                crypto: &mut boot.crypto,
                counters: &mut boot.counters,
                driver: &mut boot.driver,
                scratch: &mut scratch,
            };
            let mut recovery = RoutedOriginColdRecovery::new(
                RoutedOriginColdConfig {
                    identity_parents: [boot.bindings[2], boot.bindings[0]],
                    session_domain: domain,
                    evidence_domain: COLD_EVIDENCE_DOMAIN,
                    transaction: 84,
                    nonce: if case == "old_peer_nonce" {
                        old.responder_nonce
                    } else {
                        512
                    },
                    timeout_us: 400,
                    session_lifetime_us: 1200,
                    retry_us: 16,
                    max_attempts: 40,
                    proof_bytes: 16,
                },
                &[ServiceId::new(0x40).unwrap()],
                now,
            )
            .unwrap();
            let original_view = restarted.domain_get(domain).unwrap();
            let original_evidence = restarted.domain_get(COLD_EVIDENCE_DOMAIN).unwrap();
            let error = if case == "consumed" {
                Error::Replay
            } else {
                Error::Security
            };
            assert_eq!(
                recovery.drive(
                    &mut router,
                    &mut ports,
                    &mut restarted,
                    m,
                    &mut NoCallbacks,
                    |_| panic!("untrusted history must not configure business"),
                    now
                ),
                Err(error),
                "{case}"
            );
            assert_eq!(restarted.domain_get(domain), Ok(original_view));
            assert_eq!(
                restarted.domain_get(COLD_EVIDENCE_DOMAIN),
                Ok(original_evidence)
            );
        });
    }
}

#[cfg(feature = "peer-reauth")]
#[allow(clippy::too_many_lines)] // Fixture drives actual three-node wire, old/new storage and Native handles.
fn run_routed_origin_reauth(split: bool, drop_recovery_hello: bool) {
    use super::mixed_match::MeshOriginSigner;
    use ucn_runtime::{
        DriveRoutedOriginReauth, RoutedOriginControlPolicy, RoutedOriginControlRoute,
        RoutedOriginReauth, RoutedOriginReauthConfig,
    };
    let mut b = None;
    with_store(|p, m| b = Some(permanent_node_origin_fixture(1, false, 127, p, m, 1, true)));
    let b = b.unwrap();
    with_store(|pa, ma| {
        with_store(|pc, mc| {
            let a = permanent_node_origin_fixture(0, false, 127, pa, ma, 1, true);
            let c = permanent_node_origin_fixture(2, false, 127, pc, mc, 1, true);
            admit_mesh(a, b, c);
            let ids = [a.peers[2].unwrap().session, c.peers[0].unwrap().session];
            let domains = [
                rules(&[c1_path::endpoint_candidate(0, 2)])[0].domain,
                rules(&[c1_path::endpoint_candidate(2, 0)])[0].domain,
            ];
            let links = [
                (a.ingress, a.link),
                (b.ingress, b.link),
                (c.ingress, c.link),
            ];
            let proof_a = Box::leak(Box::new(test_cipher::FixtureOriginProof::new(None)));
            let proof_c = Box::leak(Box::new(test_cipher::FixtureOriginProof::new(None)));
            let rule = RoutedOriginControlRoute {
                service: ServiceId::new(0x43).unwrap(),
                pair: [fixed_binding(0), fixed_binding(2)],
                policy: RoutedOriginControlPolicy::AllowSignedPlaintext,
            };
            let configure = |node: &mut MeshRouted| {
                assert_eq!(
                    node.register_origin_reauth_route(RoutedOriginControlRoute {
                        policy: RoutedOriginControlPolicy::RequireConfidentiality,
                        ..rule
                    }),
                    Err(Error::Policy)
                );
                node.register_origin_reauth_route(rule).unwrap();
            };
            let ((mut a, ar, at, _), _, _) = native_root_fixture_with(
                a,
                false,
                0,
                None,
                Some(2),
                Some(([0x19; 32], 3)),
                configure,
                Some(proof_a),
            );
            let ((mut b, _, bt, _), _, _) =
                native_root_fixture_with(b, false, 0, None, None, None, configure, None);
            let ((mut c, cr, ct, _), _, _) = native_root_fixture_with(
                c,
                false,
                0,
                None,
                Some(0),
                Some(([0x19; 32], 3)),
                configure,
                Some(proof_c),
            );
            let pubs = [
                a.commands().publisher(1).unwrap(),
                c.commands().publisher(1).unwrap(),
            ];
            let [mut sa, mut sc] = core::array::from_fn(|i| {
                RoutedOriginReauth::new(RoutedOriginReauthConfig {
                    predecessor: ids[i],
                    domain: domains[i],
                    initiator: i == 0,
                    transaction: if i == 0 { 51 } else { 0 },
                    nonce: 600 + i as u64,
                    timeout_us: 420,
                    session_lifetime_us: 1200,
                    retry_us: 12,
                    max_attempts: 22,
                    proof_bytes: 16,
                })
                .unwrap()
            });
            let mut sign_a = MeshOriginSigner(proof_a);
            let mut sign_c = MeshOriginSigner(proof_c);
            let allocate_acl = |next: &HandshakeCandidate| {
                let rules: Vec<_> = [0x40, 0x41]
                    .into_iter()
                    .flat_map(|service| {
                        [AccessDirection::Inbound, AccessDirection::Outbound].map(|direction| {
                            AclRule {
                                peer_principal: next.peer.principal,
                                peer_binding_generation: next.peer.generation,
                                context_fingerprint: next.origin_fingerprint,
                                service: ServiceId::new(service).unwrap(),
                                protocol_opcode: 0,
                                direction,
                            }
                        })
                    })
                    .collect();
                Ok(Box::leak(rules.into_boxed_slice()) as &'static [AclRule])
            };
            let mut wire = VecDeque::new();
            let mut begin = false;
            let mut old_sent = [false; 2];
            let mut new_sent = [false; 2];
            let mut held = [false; 2];
            let mut retries = 0;
            let mut expired = [false; 2];
            let mut rearmed = false;
            let mut recovery_started_at = 0;
            let mut dropped_response = 0;
            let mut dropped_recovery = 0;
            if split {
                assert_eq!(sa.rearm_recovery(52, 700, 30), Err(Error::State));
                assert_eq!(sc.rearm_recovery(0, 701, 30), Err(Error::State));
            }
            for now in 31..1400 {
                if begin && (!rearmed || now >= recovery_started_at + 8) {
                    let maintain_a = a.maintain(
                        DriveRoutedOriginReauth {
                            state: &mut sa,
                            persistence: pa,
                            store: ma,
                            signer: &mut sign_a,
                            configure_acl: allocate_acl,
                        },
                        now,
                    );
                    let maintain_c = c.maintain(
                        DriveRoutedOriginReauth {
                            state: &mut sc,
                            persistence: pc,
                            store: mc,
                            signer: &mut sign_c,
                            configure_acl: allocate_acl,
                        },
                        now,
                    );
                    if drop_recovery_hello && rearmed && maintain_a == Err(Error::Exhausted) {
                        assert!(
                            now < recovery_started_at + 420,
                            "exhaustion must not wait for TTL"
                        );
                        assert!(dropped_recovery >= 16);
                        assert_eq!(sa.installed(), None);
                        assert_eq!(sc.installed(), None);
                        assert_eq!(pa.domain_get(domains[0]).unwrap().record_generation, 2);
                        assert_eq!(pc.domain_get(domains[1]).unwrap().record_generation, 1);
                        assert_eq!(
                            a.commands().publish(pubs[0], &[9, 2, 3]),
                            Err(Error::Access)
                        );
                        return;
                    }
                    for (idx, progress) in [maintain_a, maintain_c].into_iter().enumerate() {
                        if split && !rearmed && progress == Err(Error::Timeout) {
                            expired[idx] = true;
                        } else {
                            progress.unwrap_or_else(|err| {
                                panic!("peer {idx} maintenance at {now} rearmed={rearmed}: {err:?}")
                            });
                        }
                    }
                    if split && !rearmed && expired == [true, true] {
                        assert!(dropped_response > 0);
                        assert_eq!(sa.installed(), None);
                        assert_eq!(sc.installed(), None);
                        assert_eq!(
                            a.commands().publish(pubs[0], &[9, 2, 3]),
                            Err(Error::Access)
                        );
                        assert_eq!(pa.domain_get(domains[0]).unwrap().record_generation, 2);
                        assert_eq!(pc.domain_get(domains[1]).unwrap().record_generation, 1);
                        assert_eq!(sa.rearm_recovery(51, 700, now), Err(Error::State));
                        sa.rearm_recovery(52, 700, now).unwrap();
                        sc.rearm_recovery(0, 701, now).unwrap();
                        assert_eq!(sa.rearm_recovery(53, 701, now), Err(Error::State));
                        rearmed = true;
                        recovery_started_at = now;
                    }
                    if !held[0] && pa.domain_get(domains[0]).unwrap().pending {
                        assert_eq!(a.stop(), Err(Error::State));
                        held[0] = true;
                    }
                    if !held[1] && pc.domain_get(domains[1]).unwrap().pending {
                        assert_eq!(c.stop(), Err(Error::State));
                        held[1] = true;
                    }
                }
                for (src, (root, out)) in [(&mut a, at), (&mut b, bt), (&mut c, ct)]
                    .into_iter()
                    .enumerate()
                {
                    root.step(now, 48).unwrap();
                    root.dispatch(now, 8).unwrap();
                    for (to, frame) in out.borrow_mut().drain(..) {
                        if drop_recovery_hello
                            && rearmed
                            && src == 1
                            && to == 102
                            && frame.first() == Some(&0x61)
                            && frame.get(13..15) == Some(&[0, 0x17])
                        {
                            dropped_recovery += 1;
                            continue;
                        }
                        if split
                            && !rearmed
                            && src == 1
                            && to == 102
                            && frame.first() == Some(&0x61)
                            && frame.get(13..15) == Some(&[0, 0x19])
                        {
                            dropped_response += 1;
                            continue;
                        }
                        if src == 1
                            && to == 100
                            && frame.first() == Some(&0x61)
                            && frame.get(13..15) == Some(&[0, 0x1a])
                            && frame.get(17) == Some(&if split { 3 } else { 2 })
                        {
                            retries += 1;
                            if retries == 1 {
                                continue;
                            } // The final ACCEPT fragment was physically sent but lost.
                        }
                        wire.push_back((src, usize::try_from(to - 100).unwrap(), frame));
                    }
                }
                for _ in 0..wire.len() {
                    let (source, target, frame) = wire.pop_front().unwrap();
                    match links[target].0.rx_publish(
                        links[target].1,
                        &frame,
                        RxMeta {
                            timestamp_us: now,
                            sender_discriminator: 100 + u32::try_from(source).unwrap(),
                        },
                    ) {
                        Ok(_) => (),
                        Err(Error::NoSpace) => wire.push_back((source, target, frame)),
                        other => panic!("unexpected carrier RX {other:?}"),
                    }
                }
                for (i, root) in [a.commands(), c.commands()].into_iter().enumerate() {
                    if !old_sent[i] {
                        old_sent[i] = root.publish(pubs[i], &[1, 2, 3]).is_ok();
                    }
                    if sa.installed().is_some() && sc.installed().is_some() && !new_sent[i] {
                        new_sent[i] = root.publish(pubs[i], &[5, 6, 7]).is_ok();
                    }
                }
                begin |= [ar, cr].iter().all(|r| r.0.borrow().len() == 1);
                if [ar, cr].iter().all(|r| r.0.borrow().len() == 2) {
                    assert!(retries >= 2);
                    assert_eq!(held, [true; 2]);
                    for samples in [ar, cr] {
                        let samples = samples.0.borrow();
                        assert_eq!(&samples[0].payload[..3], &[1, 2, 3]);
                        assert_eq!(&samples[1].payload[..3], &[5, 6, 7]);
                    }
                    assert_eq!(
                        pa.domain_get(domains[0]).unwrap().record_generation,
                        if split { 3 } else { 2 }
                    );
                    assert_eq!(pc.domain_get(domains[1]).unwrap().record_generation, 2);
                    let mut records = [[0; ucn_security::SESSION_RECORD_BYTES]; 2];
                    pa.copy_body(domains[0], &mut records[0]).unwrap();
                    pc.copy_body(domains[1], &mut records[1]).unwrap();
                    let expected = if split { 3 } else { 2 };
                    for raw in records {
                        let (_, _, session) = ucn_security::decode_session_record(&raw).unwrap();
                        assert_eq!(session.session_generation.get(), expected);
                        assert_eq!(session.origin_tx.key_generation, expected);
                        assert_eq!(session.origin_rx.key_generation, expected);
                        if split {
                            // Both Ends' lifetime captures rearm, not their first drive or HELLO.
                            assert_eq!(session.expires_at_us, recovery_started_at + 1200);
                        }
                    }
                    return;
                }
            }
            panic!(
                "Rust Origin phases: initiated={begin}, A={:?}, C={:?}, Accepts={retries}; durable A/C={:?}/{:?}",
                sa.installed(),
                sc.installed(),
                pa.domain_get(domains[0]),
                pc.domain_get(domains[1])
            );
        });
    });
}

#[test]
fn native_origin_fence_waits_for_exact_submitted_match_holder() {
    let [a, b, c] = permanent_nodes(false);
    let old = a.peers[2].unwrap().session;
    let links = [
        (a.ingress, a.link),
        (b.ingress, b.link),
        (c.ingress, c.link),
    ];
    let probe = Box::leak(Box::new(ReplyProbe {
        armed: Cell::new(true),
        token: Cell::new(None),
        unknown_cancel: false,
        hold_origin_control: true,
    }));
    let ((mut a, _, at, _), _, _) =
        native_root_fixture(a, false, 0, Some(probe), Some(2), Some(([0x19; 32], 3)));
    let (mut b, _, bt, _) = native_root(b, false);
    let ((mut c, _, ct, _), _, _) =
        native_root_fixture(c, false, 0, None, Some(0), Some(([0x19; 32], 3)));
    let mut wire = VecDeque::new();
    let (fence, token) = (31..200)
        .find_map(|now| {
            for (id, (root, out)) in [(&mut a, at), (&mut b, bt), (&mut c, ct)]
                .into_iter()
                .enumerate()
            {
                root.step(now, 48).unwrap();
                for (to, frame) in out.borrow_mut().drain(..) {
                    wire.push_back((id, usize::try_from(to - 100).unwrap(), frame));
                }
            }
            for _ in 0..wire.len() {
                let (from, to, frame) = wire.pop_front().unwrap();
                match links[to].0.rx_publish(
                    links[to].1,
                    &frame,
                    RxMeta {
                        timestamp_us: now,
                        sender_discriminator: 100 + u32::try_from(from).unwrap(),
                    },
                ) {
                    Ok(_) => (),
                    Err(Error::NoSpace) => wire.push_back((from, to, frame)),
                    other => panic!("unexpected carrier RX {other:?}"),
                }
            }
            probe.token.get().map(|token| (now + 1, token))
        })
        .expect("actual Driver submitted the 101-byte independent Origin request");
    assert_eq!(
        a.maintain(RoutedOriginControl::Fence(old), fence),
        Ok(false)
    );
    a.step(fence + 1, 48).unwrap(); // Actual cancel returns NotCancelled.
    assert_eq!(
        a.maintain(RoutedOriginControl::Drained(old), fence + 1),
        Ok(false)
    );
    let unreachable = |_: &mut SecurityOwner<'_, 4, 8>,
                       _: &mut test_cipher::TestCrypto,
                       _: &mut Counters|
     -> Result<SessionHandle> {
        panic!("a real physical holder must prevent durable staging")
    };
    assert_eq!(
        a.maintain(RoutedOriginHandoff::new(old, unreachable), fence + 1),
        Err(Error::State)
    );
    links[0]
        .0
        .tx_complete(token, TerminalOutcome::Success)
        .unwrap();
    assert_eq!(
        a.maintain(RoutedOriginControl::Drained(old), fence + 1),
        Ok(false)
    );
    assert!((fence + 2..fence + 32).any(|now| {
        a.step(now, 48).unwrap();
        a.maintain(RoutedOriginControl::Drained(old), now).unwrap()
    }));
    assert!(
        !at.borrow()
            .iter()
            .any(|(_, frame)| frame.len() == 101 && frame[0] == 0x61)
    );
}

#[test]
fn native_origin_handoff_preserves_fenced_group_on_reused_context_or_partial_acl() {
    with_store(|store, media| {
        let gate = Box::leak(Box::new(CallbackGate::new(101).unwrap()));
        let ingress = Box::leak(Box::new(MeshIngress::new(201).unwrap()));
        let domains = Box::leak(Box::new([DOMAINS[1], DOMAINS[2], DOMAINS[3]]));
        let initial = c1_path::endpoint_candidate(0, 2);
        let candidates = [candidates(0)[0], initial];
        let session_domains = Box::leak(rules(&candidates).into_boxed_slice());
        let successor = |generation: u8| {
            let mut c = initial;
            c.session_generation = PeerSessionGeneration::new(u32::from(generation)).unwrap();
            c.origin_tx.key_generation = u32::from(generation);
            c.origin_rx.key_generation = u32::from(generation);
            c.origin_fingerprint = Fingerprint::new([20 + generation; 16]).unwrap();
            c.transcript_digest = [30 + generation; 32];
            c
        };
        let unchanged = HandshakeCandidate {
            origin_fingerprint: initial.origin_fingerprint,
            ..successor(2)
        };
        let blocked = successor(3);
        let allowed = successor(4);
        let mut rules = acl(&candidates);
        rules.extend(acl(&[blocked, allowed]));
        let control: Vec<_> = rules
            .iter()
            .filter(|r| {
                r.protocol_opcode == 0
                    && (r.context_fingerprint != blocked.origin_fingerprint
                        || r.direction == AccessDirection::Inbound)
            })
            .map(|r| AclRule {
                service: ServiceId::new(0x41).unwrap(),
                ..*r
            })
            .collect();
        rules.extend(control);
        let acl = Box::leak(rules.into_boxed_slice());
        let a = Box::leak(Box::new(node(
            0,
            256,
            gate,
            ingress,
            domains,
            &candidates,
            session_domains,
            acl,
            store,
            media,
        )));
        let mut b = None;
        with_store(|store, media| b = Some(permanent_node(1, false, store, media)));
        let b = b.unwrap();
        advertise(b, a);
        let old = a.peers[2].unwrap().session;
        let hop = a.peers[1].unwrap().session;
        let ((mut root, _, _, _), _, _) =
            native_root_fixture(a, false, 0, None, Some(2), Some(([0x19; 32], 3)));

        assert_eq!(
            root.maintain(RoutedOriginControl::Drained(old), 31),
            Ok(false)
        );
        assert!(root.maintain(RoutedOriginControl::Fence(hop), 31).is_err());
        let unreachable = |_: &mut SecurityOwner<'_, 4, 8>,
                           _: &mut test_cipher::TestCrypto,
                           _: &mut Counters|
         -> Result<SessionHandle> {
            panic!("a live predecessor must not reach durable staging")
        };
        assert_eq!(
            root.maintain(RoutedOriginHandoff::new(old, unreachable), 31),
            Err(Error::State)
        );
        assert_eq!(root.maintain(RoutedOriginControl::Fence(old), 31), Ok(true));
        let old_again = |_: &mut SecurityOwner<'_, 4, 8>,
                         _: &mut test_cipher::TestCrypto,
                         _: &mut Counters| Ok(old);
        assert_eq!(
            root.maintain(RoutedOriginHandoff::new(old, old_again), 31),
            Err(Error::State)
        );
        let domain = session_domains[1].domain;
        let unchanged_handle = Cell::new(None);
        assert_eq!(
            root.maintain(
                RoutedOriginHandoff::new(
                    old,
                    |security: &mut SecurityOwner<'_, 4, 8>,
                     _: &mut test_cipher::TestCrypto,
                     counters: &mut Counters| {
                        let next = activate_at(security, store, media, unchanged, domain, 31);
                        counters
                            .0
                            .push((next, Counter(1), Hop(1), OriginCounter(1)));
                        unchanged_handle.set(Some(next));
                        Ok(next)
                    }
                ),
                32
            ),
            Err(Error::Replay)
        );
        let blocked_handle = Cell::new(None);
        assert_eq!(
            root.maintain(
                RoutedOriginHandoff::new(
                    old,
                    |security: &mut SecurityOwner<'_, 4, 8>,
                     _: &mut test_cipher::TestCrypto,
                     counters: &mut Counters| {
                        let next = activate_at(security, store, media, blocked, domain, 32);
                        counters
                            .0
                            .push((next, Counter(1), Hop(1), OriginCounter(1)));
                        blocked_handle.set(Some(next));
                        Ok(next)
                    }
                ),
                33
            ),
            Err(Error::Access)
        );
        assert_eq!(
            root.maintain(RoutedOriginControl::Drained(old), 33),
            Ok(true)
        );
        assert_eq!(
            root.maintain(
                RoutedOriginControl::Drained(blocked_handle.get().unwrap()),
                33
            ),
            Err(Error::NotFound)
        );
        assert_eq!(
            root.commands()
                .publish(root.commands().publisher(1).unwrap(), b"old"),
            Err(Error::Access)
        );

        let installed = root
            .maintain(
                RoutedOriginHandoff::new(
                    old,
                    |security: &mut SecurityOwner<'_, 4, 8>,
                     _: &mut test_cipher::TestCrypto,
                     counters: &mut Counters| {
                        security.retire_fenced(unchanged_handle.get().unwrap())?;
                        let next = activate_at(security, store, media, allowed, domain, 33);
                        counters
                            .0
                            .push((next, Counter(1), Hop(1), OriginCounter(1)));
                        Ok(next)
                    },
                ),
                34,
            )
            .unwrap();
        assert_eq!(
            root.maintain(RoutedOriginControl::Drained(old), 34),
            Err(Error::NotFound)
        );
        assert_eq!(
            root.maintain(RoutedOriginControl::Drained(installed), 34),
            Ok(false)
        );
        assert_eq!(
            root.commands()
                .publish(root.commands().publisher(1).unwrap(), b"new"),
            Err(Error::Access)
        );
    });
}
