//! Pure software carrier: only real Adapter output and recovered records cross the boundary.
use super::*;
use ucn_runtime::{ReauthCapabilityConfig, RoutedColdH1Permit};

struct LinkToRelay<'a>(&'a mut MediaDriver);
impl TxDriver for LinkToRelay<'_> {
    fn submit(&mut self, link: LinkHandle, bytes: &[u8], token: TxToken) -> DriverSubmit {
        self.0.submit_peer(link, 101, bytes, token)
    }
    fn cancel(&mut self, token: TxToken) -> DriverCancel {
        self.0.cancel(token)
    }
}

#[allow(clippy::too_many_arguments, clippy::too_many_lines)]
pub(super) fn exchange(
    peer: &mut MeshPeer,
    node: &mut Node<'static>,
    store: &mut Store<'_>,
    media: &mut MeshMedia,
    signer: &mut MeshOriginSigner,
    crypto: &mut test_cipher::TestCrypto,
    driver: &mut MediaDriver,
    outbox: &Outbox,
    scratch: &mut SecurityPacketWorkspace<320>,
    start: u64,
) -> (u64, RoutedColdH1Permit, MeshRouted) {
    assert!(node.peers.iter().all(Option::is_none));
    assert!(node.counters.0.is_empty());
    let domain = DOMAINS[5];
    let predecessor = check_session(store, domain, 1);
    let mut raw = [0; flash::BODY];
    let n = store.copy_body(domain, &mut raw).unwrap();
    let base = DurabilityBase::from_view(
        1,
        22,
        store.domain_get(domain).unwrap(),
        &raw[..n],
        start + 1600,
        8,
        &mut CodecWorkspace::new(),
    )
    .unwrap();
    let config = BootstrapConfig {
        owner: 911,
        realm: node.security.realm(),
        width: node.security.address_width(),
        link: node.link,
        gate: node.identity.callback_gate(),
        lifetime_us: 440,
        retry_us: 12,
        max_attempts: 120,
    };
    let reopen = node.adapter.link_handle(1).unwrap();
    node.adapter.try_set_rx_enabled(false).unwrap();
    let mut leaf = PeerReauthRuntime::<256>::new_cold(
        config,
        PeerReauthPolicy {
            initiator: false,
            transaction: 0,
            nonce: 0x91_4402,
            peer_discriminator: 101,
            proof_bytes: 16,
            generation: 1,
            session_lifetime_us: 1600,
        },
        &node.adapter,
        &node.identity,
        node.bindings[2],
        node.bindings[1],
        &node.security,
        base,
        start,
    )
    .unwrap();
    node.adapter.try_set_rx_enabled(true).unwrap();
    leaf.enable_capability(ReauthCapabilityConfig {
        owner: 912,
        local: node.caps.local().0,
        requirements: crate::join_tests::capability_join::requirements(),
        service: ServiceId::new(0x40).unwrap(),
        lifetime_us: 400,
        retry_us: 12,
        max_attempts: 24,
        capability_lease_us: 2500,
        discovery_lease_us: 2500,
    })
    .unwrap();
    leaf.start_restart_wake(&node.adapter, signer, 0x92_1103, start)
        .unwrap();
    driver.reply_probe = None;
    let mut carrier = LinkToRelay(driver);
    let mut queue = VecDeque::new();
    let mut seen = [0usize; 5];
    let mut wake_loss = None;
    let mut retried = false;
    let mut last = None;
    let mut durable = false;
    let mut capability_packets = [[0usize; 8]; 2];
    for tick in start..start + 440 {
        leaf.retire_with_capability(&mut node.adapter, &mut carrier, tick)
            .unwrap();
        let incoming = !queue.is_empty();
        receive_one(node.ingress, node.link, &mut queue, tick);
        match leaf.receive_with_capability(
            &mut node.adapter,
            &mut node.security,
            signer,
            crypto,
            scratch,
            tick,
        ) {
            Ok(_) | Err(Error::Replay) if incoming => {}
            Err(Error::NotFound) if !incoming => {}
            got => panic!(
                "silent Rust H1 RX at {tick} alert {got:?}: {last:?}, phase={:?}",
                leaf.phase()
            ),
        }
        if leaf.phase() == PeerReauthPhase::AwaitDurability && !durable {
            leaf.persist(
                &node.adapter,
                &mut node.security,
                crypto,
                signer,
                store,
                tick,
            )
            .unwrap();
            let candidate = leaf.record().candidate(false, 1, start, u64::MAX).unwrap();
            leaf.bind_pending_session_acl(
                &mut node.security,
                h1_acl(
                    predecessor.peer,
                    candidate.origin_fingerprint,
                    candidate.hop_fingerprint,
                ),
            )
            .unwrap();
            pump(store, media, tick);
            assert!(
                leaf.finish_durability(&node.adapter, &mut node.security, store, tick)
                    .unwrap()
            );
            durable = true;
        }
        let mut unused = (Counter(1), Hop(1));
        let (counter, hop) = if let Ok(p) = leaf.session(&node.adapter, &node.security, tick) {
            if node.counters.0.is_empty() {
                let current = check_session(store, domain, 2);
                assert_ne!(current.hop_fingerprint, predecessor.hop_fingerprint);
                assert_eq!(current.hop_tx.unwrap().key_generation, 2);
                assert_eq!(current.hop_rx.unwrap().key_generation, 2);
                node.counters
                    .0
                    .push((p.session, Counter(1), Hop(1), OriginCounter(1)));
            }
            let (_, counter, hop, _) = node
                .counters
                .0
                .iter_mut()
                .find(|v| v.0 == p.session)
                .unwrap();
            (counter, hop)
        } else {
            (&mut unused.0, &mut unused.1)
        };
        leaf.drive_with_capability(
            &mut node.adapter,
            &mut node.security,
            signer,
            crypto,
            counter,
            hop,
            &mut carrier,
            scratch,
            tick,
        )
        .unwrap_or_else(|e| {
            panic!(
                "silent Rust H1 TX at {tick}: {e:?}; {:?}; {last:?}",
                leaf.phase()
            )
        });
        for (locator, frame) in core::mem::take(&mut *outbox.borrow_mut()) {
            assert_eq!(locator, 101);
            record_cap(&frame, &mut capability_packets[0]);
            if let Some(index) = reauth_op(&frame) {
                seen[index] += 1;
                if index == 4 && frame[31] == 0 {
                    if let Some(ref original) = wake_loss {
                        assert_eq!(original, &frame, "Wake retry must preserve signed bytes");
                        retried = true;
                    } else {
                        wake_loss = Some(frame);
                        continue;
                    }
                }
            }
            assert!(peer.run('r', tick, &frame).frames.is_empty());
        }
        let row = peer.run('s', tick, &[]);
        last = Some((row.result, row.reauth_step, row.h1_publication));
        for frame in row.frames {
            record_cap(&frame, &mut capability_packets[1]);
            if let Some(index) = reauth_op(&frame) {
                seen[index] += 1;
            }
            queue.push_back(frame);
        }
        if queue.is_empty()
            && row.h1_publication == Some((2, 2))
            && leaf
                .native_handoff_ready(&node.adapter, &node.security, tick)
                .is_ok()
        {
            let published = leaf.session(&node.adapter, &node.security, tick).unwrap();
            let generation = node
                .security
                .session_get(published.session, published.facts)
                .unwrap()
                .session_generation;
            // This product pins the local route namespace to its authenticated H1.
            // Build the fresh Owner from that publication, never from a fixture generation.
            let mut routed = MeshRouted::new(
                route_config(918),
                RouteConfig {
                    local_session_generation: generation,
                    ..node.routes.config()
                },
                100,
                DatagramConfig {
                    lifetime_us: 1500,
                    max_hops: HopLimit::new(8).unwrap(),
                    required_capability_bits: 0,
                },
                node.identity.callback_gate(),
            )
            .unwrap();
            let permit = routed
                .adopt_cold_h1(
                    &mut leaf,
                    &node.identity,
                    &node.security,
                    &mut node.caps,
                    &node.adapter,
                    1,
                    101,
                    tick,
                )
                .unwrap();
            assert!(
                !seen.contains(&0) && retried,
                "actual Wake + four signed flights: {seen:?}"
            );
            assert_eq!(
                node.adapter.link_handle(1).unwrap(),
                reopen,
                "no local Link reopen"
            );
            let (counter, hop) = node.counters.counters(permit.peer().session).unwrap();
            assert!(
                counter.preview().unwrap().get() > 1 && hop.preview().unwrap().get() > 1,
                "Capability must advance the same counter domain that Route will use"
            );
            node.peers[1] = Some(permit.peer());
            return (tick + 1, permit, routed);
        }
    }
    panic!(
        "no autonomous adjacent recovery: {seen:?}, {last:?}, {:?}, cap={:?} packets={capability_packets:?}",
        leaf.phase(),
        leaf.capability_phase(),
    );
}

fn record_cap(frame: &[u8], counts: &mut [usize; 8]) {
    if frame.first() == Some(&0x60) && frame.get(27) == Some(&1) {
        if let Some(index) = frame.get(28).and_then(|op| op.checked_sub(1)) {
            if let Some(n) = counts.get_mut(usize::from(index)) {
                *n += 1;
            }
        }
    }
}

fn reauth_op(frame: &[u8]) -> Option<usize> {
    if frame.len() < 47 || frame[0] != 0x60 {
        return None;
    }
    [16, 17, 18, 20, 27]
        .iter()
        .position(|&op| frame[27..29] == [0, op])
}

fn h1_acl(peer: Binding, origin: Fingerprint, hop: Fingerprint) -> &'static [AclRule] {
    let mut rules = Vec::new();
    for direction in [AccessDirection::Inbound, AccessDirection::Outbound] {
        for service in [0x40, 0x41] {
            for context_fingerprint in [origin, hop] {
                rules.push(AclRule {
                    peer_principal: peer.principal,
                    peer_binding_generation: peer.generation,
                    context_fingerprint,
                    service: ServiceId::new(service).unwrap(),
                    protocol_opcode: 0,
                    direction,
                });
            }
        }
        for op in [0x201, 0x202, 0x203, 0x206] {
            rules.push(AclRule {
                peer_principal: peer.principal,
                peer_binding_generation: peer.generation,
                context_fingerprint: origin,
                service: ServiceId::new(0x40).unwrap(),
                protocol_opcode: op,
                direction,
            });
        }
        for (ops, service, fp) in [(0x101..=0x108, 0x40, origin), (0x17..=0x1a, 0x43, hop)] {
            for op in ops {
                rules.push(AclRule {
                    peer_principal: peer.principal,
                    peer_binding_generation: peer.generation,
                    context_fingerprint: fp,
                    service: ServiceId::new(service).unwrap(),
                    protocol_opcode: op,
                    direction,
                });
            }
        }
    }
    Box::leak(rules.into_boxed_slice())
}
