//! Actual three-node Native roots and signed, durable AB Reauth; AC Origin is independent.
use super::*;
use crate::join_tests::reauth_tests::Signer;
use ucn_runtime::{
    RoutedLinkReopen, RoutedPeerControl as Control, RoutedReauthIo, RoutedReauthResolution,
    RoutedReauthVisit,
};

type Reauth = PeerReauthRuntime<'static, 'static, 256>;
type Native = NativeRoot<4, NativeMeshBackend>;
type Ports<'v> = RoutedReauthIo<
    'v,
    'static,
    'static,
    'static,
    MediaDriver,
    test_cipher::TestCrypto,
    Counters,
    3,
    4,
    8,
    2,
    1,
    1,
    256,
    320,
>;
type Wire = VecDeque<(usize, usize, Vec<u8>)>;
type Cable = [(&'static MeshIngress, LinkHandle); 3];

struct Directed<'a>(&'a mut MediaDriver, u32);
impl TxDriver for Directed<'_> {
    fn submit(&mut self, link: LinkHandle, bytes: &[u8], token: TxToken) -> DriverSubmit {
        self.0.submit_peer(link, self.1, bytes, token)
    }
    fn cancel(&mut self, token: TxToken) -> DriverCancel {
        self.0.cancel(token)
    }
}

fn visit<T>(
    root: &mut Native,
    peer: RoutePeerHandle,
    now: u64,
    f: impl for<'v> FnOnce(Ports<'v>, u64) -> Result<T>,
) -> Result<T> {
    root.maintain(
        RoutedReauthVisit {
            predecessor: peer,
            visit: f,
        },
        now,
    )
}

fn begin(
    root: &mut Native,
    handle: RoutePeerHandle,
    store: &Store<'_>,
    initiator: bool,
    now: u64,
) -> Reauth {
    visit(root, handle, now, |io, now| {
        assert!(
            io.adapter.tx_is_quiescent() && io.adapter.rx_is_idle(),
            "Reauth must begin on a genuinely idle adapter: {initiator}"
        );
        let domain = DOMAINS[if initiator { 5 } else { 4 }];
        let mut raw = [0; flash::BODY];
        let n = store.copy_body(domain, &mut raw)?;
        let base = DurabilityBase::from_view(
            1,
            22,
            store.domain_get(domain)?,
            &raw[..n],
            now + 1200,
            8,
            &mut CodecWorkspace::new(),
        )?;
        let config = BootstrapConfig {
            owner: if initiator { 501 } else { 601 },
            realm: io.security.realm(),
            width: io.security.address_width(),
            link: io.link,
            gate: io.security.callback_gate(),
            lifetime_us: 1000,
            retry_us: 24,
            max_attempts: 100,
        };
        io.adapter.try_set_rx_enabled(false)?;
        let reauth = Reauth::new(
            config,
            PeerReauthPolicy {
                initiator,
                transaction: if initiator { 501 } else { 0 },
                nonce: if initiator { 303 } else { 404 },
                peer_discriminator: io.locator,
                proof_bytes: 32,
                generation: 1,
                session_lifetime_us: 2200,
            },
            io.adapter,
            io.identity,
            io.parents[0],
            io.parents[1],
            io.security,
            base,
            now,
        );
        io.adapter.try_set_rx_enabled(true)?;
        let mut reauth = reauth?;
        reauth.enable_capability(ReauthCapabilityConfig {
            owner: config.owner + 1,
            local: io.local_capability,
            requirements: super::super::capability_join::requirements(),
            service: ServiceId::new(0x40)?,
            lifetime_us: 700,
            retry_us: 24,
            max_attempts: 20,
            capability_lease_us: 2500,
            discovery_lease_us: 2500,
        })?;
        if initiator {
            reauth.start(io.adapter, &mut Signer::new(), now)?;
        }
        Ok(reauth)
    })
    .unwrap()
}

fn new_acl(c: HandshakeCandidate) -> &'static [AclRule] {
    let mut rules = acl(&[c]);
    for op in 0x101..=0x108 {
        for direction in [AccessDirection::Inbound, AccessDirection::Outbound] {
            let rule = AclRule {
                peer_principal: c.peer.principal,
                peer_binding_generation: c.peer.generation,
                context_fingerprint: c.origin_fingerprint,
                service: ServiceId::new(0x40).unwrap(),
                protocol_opcode: op,
                direction,
            };
            if !rules.contains(&rule) {
                rules.push(rule);
            }
        }
    }
    Box::leak(rules.into_boxed_slice())
}

#[allow(clippy::too_many_arguments)] // Separate actual local Owner, media and reauthentication leaf.
fn side(
    io: Ports<'_>,
    r: &mut Reauth,
    store: &mut Store<'_>,
    flash: &mut MeshMedia,
    now: u64,
    start: u64,
    initiator: bool,
    incoming: bool,
    hold_initial_ack: bool,
) -> Result<bool> {
    let mut signer = Signer::new();
    let mut driver = Directed(io.driver, io.locator);
    let (a, s) = (io.adapter, io.security);
    r.retire_with_capability(a, &mut driver, now)?;
    match r.receive_with_capability(a, s, &mut signer, io.crypto, io.scratch, now) {
        Ok(_) if incoming => {}
        Err(Error::NotFound) if !incoming => {}
        Err(Error::Replay) if incoming && r.phase() == PeerReauthPhase::Established => {}
        other => panic!("unexpected scoped RX ({incoming}): {other:?}"),
    }
    if r.phase() == PeerReauthPhase::AwaitDurability {
        let deadline = io
            .parents
            .iter()
            .map(|h| {
                io.identity
                    .binding_get(*h, now)
                    .unwrap()
                    .local_deadline_us()
            })
            .chain([io.identity.authority_view(now)?.deadline()])
            .min()
            .unwrap();
        let record = r.record();
        let c = record.candidate(initiator, 1, start, deadline)?;
        let mut proof = ReauthCrypto {
            expected: c,
            record: Some(record),
        };
        r.persist(a, s, &mut proof, &mut signer, store, now)?;
        assert!(!r.finish_durability(a, s, store, now)?);
        r.bind_pending_session_acl(s, new_acl(c))?;
        pump(store, flash, now);
        assert!(r.finish_durability(a, s, store, now)?);
    }
    let mut before_counter = Counter(1);
    let mut before_hop = Hop(1);
    let counters = if let Ok(peer) = r.session(a, s, now) {
        if !io.counters.0.iter().any(|x| x.0 == peer.session) {
            io.counters
                .0
                .push((peer.session, Counter(1), Hop(1), OriginCounter(1)));
        }
        let (_, c, h, _) = io
            .counters
            .0
            .iter_mut()
            .find(|x| x.0 == peer.session)
            .unwrap();
        (c, h)
    } else {
        (&mut before_counter, &mut before_hop)
    };
    if hold_initial_ack && r.capability_phase() == Some(CapabilityPhase::Confirmed) {
        assert_eq!(r.native_handoff_ready(a, s, now), Err(Error::State));
        return Ok(false);
    }
    r.drive_with_capability(
        a,
        s,
        &mut signer,
        io.crypto,
        counters.0,
        counters.1,
        &mut driver,
        io.scratch,
        now,
    )?;
    Ok(r.native_handoff_ready(a, s, now).is_ok())
}

fn collect(out: &Outbox, origin: usize, wire: &mut Wire) {
    for (to, bytes) in core::mem::take(&mut *out.borrow_mut()) {
        wire.push_back((origin, usize::try_from(to - 100).unwrap(), bytes));
    }
}
fn publish_wire(cable: Cable, tx: &(usize, usize, Vec<u8>), now: u64) -> Result<()> {
    let (source, target, bytes) = tx;
    cable[*target]
        .0
        .rx_publish(
            cable[*target].1,
            bytes,
            RxMeta {
                timestamp_us: now,
                sender_discriminator: 100 + u32::try_from(*source).unwrap(),
            },
        )
        .map(|_| ())
}
fn hop_data(
    roots: &mut [Native; 3],
    out: [&Outbox; 3],
    cable: Cable,
    span: core::ops::Range<u64>,
) -> Vec<(usize, usize, Vec<u8>)> {
    let mut wire = Wire::new();
    let mut sent = Vec::new();
    for now in span {
        for (i, root) in roots.iter_mut().enumerate() {
            root.step(now, 48).unwrap();
            root.dispatch(now, 8).unwrap();
            collect(out[i], i, &mut wire);
        }
        for _ in 0..wire.len() {
            let tx = wire.pop_front().unwrap();
            match publish_wire(cable, &tx, now) {
                Ok(()) => sent.push(tx),
                Err(Error::NoSpace) => wire.push_back(tx),
                Err(e) => panic!("{e:?}"),
            }
        }
    }
    assert!(wire.is_empty());
    sent
}

#[test]
fn native_same_handles_resume_three_nodes_after_real_reauth() {
    exercise(false, TailEnd::Continue);
}

#[test]
fn native_responder_adopts_before_peer_and_replies_after_ack_loss() {
    exercise(true, TailEnd::Continue);
}
#[test]
fn stop_drains_retained_ack_only_after_its_late_completion() {
    exercise(true, TailEnd::Stop);
}
#[test]
fn refence_reports_retained_ack_until_actual_retirement() {
    exercise(true, TailEnd::Fence);
}
#[test]
fn expired_retained_ack_does_not_block_other_peer_rx() {
    exercise(true, TailEnd::Expire);
}

#[test]
fn expired_identity_refuses_reopen_without_consuming_old_link_generation() {
    with_store(|ap, am| {
        with_store(|bp, bm| {
            let a = permanent_node(0, false, ap, am);
            let b = permanent_node(1, false, bp, bm);
            advertise(a, b);
            advertise(b, a);
            let old_link = a.link;
            let ingress = a.ingress;
            let local = a.bindings[0];
            let deadline = a
                .identity
                .binding_get(local, 31)
                .unwrap()
                .local_deadline_us();
            let ((mut root, _, _, _), handles, _) =
                native_root_with_peer_filter(a, false, 0, None, Some(1));
            let predecessor = handles[1].unwrap();
            assert_eq!(root.maintain(Control::Fence(predecessor), 31), Ok(true));
            assert_eq!(
                root.maintain(
                    RoutedLinkReopen {
                        predecessor,
                        new_instance_generation: 4,
                        mtu: 256
                    },
                    deadline
                ),
                Err(Error::Access)
            );
            ingress
                .rx_publish(
                    old_link,
                    b"still physical",
                    RxMeta {
                        timestamp_us: deadline,
                        sender_discriminator: 101,
                    },
                )
                .unwrap();
        });
    });
}

#[test]
fn identity_expiring_after_reopen_does_not_arm_an_unusable_leaf() {
    with_store(|ap, am| {
        with_store(|bp, bm| {
            let a = permanent_node(0, false, ap, am);
            let b = permanent_node(1, false, bp, bm);
            advertise(a, b);
            advertise(b, a);
            let deadline = a
                .identity
                .binding_get(a.bindings[0], 31)
                .unwrap()
                .local_deadline_us();
            let ((mut root, _, _, _), handles, _) =
                native_root_with_peer_filter(a, false, 0, None, Some(1));
            let predecessor = handles[1].unwrap();
            assert_eq!(root.maintain(Control::Fence(predecessor), 31), Ok(true));
            root.maintain(
                RoutedLinkReopen {
                    predecessor,
                    new_instance_generation: 4,
                    mtu: 256,
                },
                31,
            )
            .unwrap();
            assert_eq!(
                visit(&mut root, predecessor, deadline, |_, _| Ok(())),
                Err(Error::Access)
            );
            root.stop().unwrap();
        });
    });
}

#[test]
#[allow(clippy::too_many_lines)] // Assert the real cable/owners at each distinct cutover boundary.
fn same_slot_reopen_requires_fence_and_idle_adapter_then_resumes_original_handles() {
    with_store(|ap, am| {
        with_store(|bp, bm| {
            let a = permanent_node(0, false, ap, am);
            let b = permanent_node(1, false, bp, bm);
            advertise(a, b);
            advertise(b, a);
            let mut cable = [
                (a.ingress, a.link),
                (b.ingress, b.link),
                (a.ingress, a.link),
            ];
            let ((mut a, ar, ao, _), ah, _) =
                native_root_with_peer_filter(a, false, 0, None, Some(1));
            let ((mut b, br, bo, _), bh, _) =
                native_root_with_peer_filter(b, false, 0, None, Some(0));
            let old_a = ah[1].unwrap();
            let old_b = bh[0].unwrap();
            let pub_a = a.commands().publisher(1).unwrap();
            let pub_b = b.commands().publisher(1).unwrap();
            a.commands().publish(pub_a, b"one").unwrap();
            let mut delayed = None;
            let mut roots = [a, b];
            for t in 31..100 {
                if t == 60 {
                    roots[0].commands().publish(pub_a, b"old").unwrap();
                }
                for root in &mut roots {
                    root.step(t, 48).unwrap();
                    root.dispatch(t, 8).unwrap();
                }
                let mut frames = Wire::new();
                collect(ao, 0, &mut frames);
                collect(bo, 1, &mut frames);
                for frame in frames {
                    if t >= 60 && frame.0 == 0 && frame.2[0] & 15 == 1 {
                        assert!(delayed.replace(frame).is_none());
                    } else {
                        publish_wire(cable, &frame, t).unwrap();
                    }
                }
            }
            [a, b] = roots;
            assert_eq!(br.0.borrow().len(), 1);
            let reopen = |predecessor| RoutedLinkReopen {
                predecessor,
                new_instance_generation: 4,
                mtu: 256,
            };
            let old_link = cable[0].1;
            assert_eq!(a.maintain(reopen(old_a), 100), Err(Error::State));
            a.maintain(Control::Fence(old_a), 100).unwrap();
            b.maintain(Control::Fence(old_b), 100).unwrap();
            let meta = RxMeta {
                timestamp_us: 100,
                sender_discriminator: 101,
            };
            cable[0].0.rx_publish(old_link, b"queued", meta).unwrap();
            assert_eq!(a.maintain(reopen(old_a), 100), Err(Error::State));
            a.step(101, 48).unwrap();
            assert_eq!(
                a.maintain(
                    RoutedLinkReopen {
                        new_instance_generation: old_link.instance_generation(),
                        ..reopen(old_a)
                    },
                    101
                ),
                Err(Error::Argument)
            );
            assert_eq!(
                a.maintain(
                    RoutedLinkReopen {
                        mtu: 126,
                        ..reopen(old_a)
                    },
                    101
                ),
                Err(Error::Config)
            );
            cable[0].1 = a.maintain(reopen(old_a), 101).unwrap();
            cable[1].1 = b
                .maintain(
                    RoutedLinkReopen {
                        new_instance_generation: 10,
                        ..reopen(old_b)
                    },
                    101,
                )
                .unwrap();
            assert_eq!(
                (
                    cable[0].1.adapter_instance(),
                    cable[0].1.slot(),
                    cable[0].1.instance_generation()
                ),
                (old_link.adapter_instance(), old_link.slot(), 4)
            );
            assert_eq!(
                cable[0].0.rx_publish(old_link, b"late", meta),
                Err(Error::NotFound)
            );
            assert_eq!(a.maintain(Control::Drained(old_a), 101), Ok(true));
            let mut ra = begin(&mut a, old_a, ap, true, 101);
            let mut rb = begin(&mut b, old_b, bp, false, 101);
            assert_eq!(ra.record().initiator_link, (old_link.slot() + 1, 4));
            assert_eq!(
                a.maintain(
                    RoutedLinkReopen {
                        new_instance_generation: 5,
                        ..reopen(old_a)
                    },
                    101
                ),
                Err(Error::State)
            );
            let mut received = [false; 2];
            let mut adopted = [false; 2];
            for now in 102..700 {
                let ready = [
                    !adopted[0]
                        && visit(&mut a, old_a, now, |io, t| {
                            side(io, &mut ra, ap, am, t, 101, true, received[0], false)
                        })
                        .unwrap(),
                    !adopted[1]
                        && visit(&mut b, old_b, now, |io, t| {
                            side(io, &mut rb, bp, bm, t, 101, false, received[1], false)
                        })
                        .unwrap(),
                ];
                let mut frames = Wire::new();
                collect(ao, 0, &mut frames);
                collect(bo, 1, &mut frames);
                received = [false; 2];
                for frame in frames {
                    received[frame.1] = true;
                    publish_wire(cable, &frame, now).unwrap();
                }
                for (index, (root, old, leaf)) in
                    [(&mut a, old_a, &mut ra), (&mut b, old_b, &mut rb)]
                        .into_iter()
                        .enumerate()
                {
                    if ready[index] && !received[index] {
                        assert_ne!(
                            root.maintain(
                                RoutedReauthResolution::Adopt {
                                    predecessor: old,
                                    successor: leaf
                                },
                                now
                            )
                            .unwrap(),
                            old
                        );
                        adopted[index] = true;
                    }
                    root.step(now, 48).unwrap();
                }
                if adopted == [true; 2] {
                    break;
                }
            }
            assert_eq!(adopted, [true; 2]);
            assert_eq!(ra.record().responder_link, (cable[1].1.slot() + 1, 10));
            publish_wire(cable, &delayed.unwrap(), 700).unwrap();
            a.commands().publish(pub_a, b"new").unwrap();
            b.commands().publish(pub_b, b"two").unwrap();
            for t in 700..830 {
                for root in [&mut a, &mut b] {
                    root.step(t, 48).unwrap();
                    root.dispatch(t, 8).unwrap();
                }
                let mut frames = Wire::new();
                collect(ao, 0, &mut frames);
                collect(bo, 1, &mut frames);
                for frame in frames {
                    publish_wire(cable, &frame, t).unwrap();
                }
            }
            assert_eq!(
                br.0.borrow().len(),
                2,
                "first late old ciphertext is not delivered"
            );
            assert_eq!(&br.0.borrow()[1].payload[..3], b"new");
            assert_eq!(&ar.0.borrow()[0].payload[..3], b"two");
        });
    });
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum TailEnd {
    Continue,
    Stop,
    Fence,
    Expire,
}

#[test]
fn stop_waits_for_real_late_completion_of_attached_reauth() {
    struct InFlight(Option<TxToken>);
    impl TxDriver for InFlight {
        fn submit(&mut self, _: LinkHandle, _: &[u8], token: TxToken) -> DriverSubmit {
            assert!(self.0.replace(token).is_none());
            DriverSubmit::Submitted
        }
        fn cancel(&mut self, _: TxToken) -> DriverCancel {
            DriverCancel::Unknown
        }
    }
    with_store(|ap, am| {
        with_store(|bp, bm| {
            with_store(|cp, cm| {
                let [a, b, c] = [
                    permanent_node(0, false, ap, am),
                    permanent_node(1, false, bp, bm),
                    permanent_node(2, false, cp, cm),
                ];
                admit_mesh(a, b, c);
                let ingress = a.ingress;
                let ((mut root, _, _, _), peers, _) = native_root_with_neighbors(a, false, 0);
                let old = peers[1].unwrap();
                root.maintain(Control::Fence(old), 31).unwrap();
                let mut leaf = begin(&mut root, old, ap, true, 31);
                let mut driver = InFlight(None);
                visit(&mut root, old, 32, |io, t| {
                    assert!(leaf.drive(io.adapter, &mut Signer::new(), &mut driver, t)?);
                    leaf.stop(io.adapter, io.security)?;
                    Ok(())
                })
                .unwrap();
                assert_eq!(root.stop(), Err(Error::State));
                root.step(33, 16).unwrap();
                assert!(!root.quiescent());
                let reopen = RoutedLinkReopen {
                    predecessor: old,
                    new_instance_generation: 4,
                    mtu: 256,
                };
                assert_eq!(root.maintain(reopen, 33), Err(Error::State));
                assert_eq!(
                    root.maintain(
                        RoutedReauthResolution::ReleaseStopped {
                            predecessor: old,
                            leaf: &mut leaf
                        },
                        33
                    ),
                    Err(Error::State)
                );
                ingress
                    .tx_complete(driver.0.unwrap(), TerminalOutcome::Success)
                    .unwrap();
                visit(&mut root, old, 34, |io, t| {
                    leaf.retire_with_capability(io.adapter, &mut driver, t)
                })
                .unwrap();
                assert_eq!(
                    root.maintain(
                        RoutedReauthResolution::ReleaseStopped {
                            predecessor: old,
                            leaf: &mut leaf
                        },
                        34
                    ),
                    Ok(old)
                );
                assert_eq!(root.maintain(reopen, 34).unwrap().instance_generation(), 4);
                assert_eq!(
                    ingress.tx_complete(driver.0.unwrap(), TerminalOutcome::Success),
                    Err(Error::NotFound)
                );
                root.stop().unwrap();
                root.step(35, 32).unwrap();
                assert!(root.quiescent());
            });
        });
    });
}

#[allow(clippy::too_many_lines)] // Explicit cable faults and end-to-end behavior at each phase.
fn exercise(drop_ack: bool, tail_end: TailEnd) {
    let hold_reply = tail_end != TailEnd::Continue;
    with_store(|ap, am| {
        with_store(|bp, bm| {
            with_store(|cp, cm| {
                let [a, b, c] = [
                    permanent_node(0, false, ap, am),
                    permanent_node(1, false, bp, bm),
                    permanent_node(2, false, cp, cm),
                ];
                admit_mesh(a, b, c);
                let cable = [
                    (a.ingress, a.link),
                    (b.ingress, b.link),
                    (c.ingress, c.link),
                ];
                let ((a, ar, ao, _), ah, _) = native_root_with_neighbors(a, false, 0);
                let probe = &*Box::leak(Box::new(ReplyProbe {
                    armed: Cell::new(false),
                    token: Cell::new(None),
                    unknown_cancel: tail_end != TailEnd::Expire,
                    hold_origin_control: false,
                }));
                let ((b, br, bo, _), bh, sub_b) =
                    native_root_with_reply_probe(b, false, 0, hold_reply.then_some(probe));
                let ((c, cr, co, _), _, sub_c) = native_root_with_neighbors(c, false, 0);
                let mut roots = [a, b, c];
                let out = [ao, bo, co];
                let handles = [ah[1].unwrap(), bh[0].unwrap()];
                let pub_a = roots[0].commands().publisher(1).unwrap();
                roots[0].commands().publish(pub_a, b"one").unwrap();
                let before = hop_data(&mut roots, out, cable, 31..160);
                assert_eq!(cr.0.borrow()[0].origin_sequence, 1);
                assert_eq!(br.0.borrow()[0].origin_sequence, 1);
                let old = before
                    .iter()
                    .find(|(from, to, f)| {
                        *from == 0 && *to == 1 && f[0] == 0x61 && f[5..7] == [0, 8]
                    })
                    .unwrap()
                    .clone();
                assert_eq!(old.2.len(), 48);
                assert_eq!(
                    visit(&mut roots[0], handles[0], 160, |_, _| Ok(())),
                    Err(Error::State)
                );
                for i in 0..2 {
                    roots[i].maintain(Control::Fence(handles[i]), 161).unwrap();
                }
                // B↔C is independent even while AB is fenced.
                roots[2]
                    .commands()
                    .send(
                        1,
                        Destination {
                            address: fixed_binding(1).address,
                            binding: fixed_binding(1).generation,
                        },
                        b"gap",
                    )
                    .unwrap();
                hop_data(&mut roots, out, cable, 162..205);
                assert!(br.0.borrow().iter().any(|s| &s.payload[..3] == b"gap"));
                assert!(ar.0.borrow().is_empty());
                if !drop_ack {
                    assert_eq!(
                        roots[1].maintain(Control::Drained(handles[1]), 205),
                        Ok(true)
                    );
                    assert_eq!(
                        roots[1].maintain(
                            RoutedLinkReopen {
                                predecessor: handles[1],
                                new_instance_generation: 10,
                                mtu: 256,
                            },
                            205
                        ),
                        Err(Error::State),
                        "C is still a separately registered neighbor on B's same physical slot"
                    );
                }
                let mut leaves = [
                    Box::new(begin(&mut roots[0], handles[0], ap, true, 205)),
                    Box::new(begin(&mut roots[1], handles[1], bp, false, 205)),
                ];
                assert_eq!(
                    roots[0].maintain(
                        RoutedReauthResolution::Adopt {
                            predecessor: handles[0],
                            successor: &mut leaves[0],
                        },
                        205
                    ),
                    Err(Error::State)
                );
                let mut input = [false; 2];
                let mut committed = None;
                let mut early_checked = false;
                let mut dropped_ack = false;
                let mut repeated_ack = false;
                let mut adopted = [false; 2];
                let mut adopted_handles = handles;
                let mut responder_first = false;
                roots[2]
                    .commands()
                    .send(
                        1,
                        Destination {
                            address: fixed_binding(1).address,
                            binding: fixed_binding(1).generation,
                        },
                        b"mid",
                    )
                    .unwrap();
                // Nano-like single RX slot: deliver the third node before the first AB frame.
                // The Reauth lane must see NOT_FOUND and leave this real business frame intact.
                for t in 207..245 {
                    roots[2].step(t, 16).unwrap();
                    roots[1].step(t, 16).unwrap();
                    roots[1].dispatch(t, 8).unwrap();
                    let mut unrelated = Wire::new();
                    collect(out[2], 2, &mut unrelated);
                    collect(out[1], 1, &mut unrelated);
                    for mid in unrelated {
                        publish_wire(cable, &mid, t).unwrap();
                        if mid.0 == 2 && mid.1 == 1 {
                            assert_eq!(
                                visit(&mut roots[1], handles[1], t, |io, t| {
                                    leaves[1].receive(io.adapter, &mut Signer::new(), t)
                                }),
                                Err(Error::NotFound)
                            );
                        }
                    }
                    if br.0.borrow().iter().any(|s| &s.payload[..3] == b"mid") {
                        break;
                    }
                }
                assert!(br.0.borrow().iter().any(|s| &s.payload[..3] == b"mid"));
                for now in 245..900 {
                    let [ra, rb] = &mut leaves;
                    let left = !adopted[0]
                        && visit(&mut roots[0], handles[0], now, |io, t| {
                            side(io, ra, ap, am, t, 205, true, input[0], false)
                        })
                        .unwrap();
                    let right = !adopted[1]
                        && visit(&mut roots[1], handles[1], now, |io, t| {
                            side(io, rb, bp, bm, t, 205, false, input[1], !early_checked)
                        })
                        .unwrap();
                    if now == 245 {
                        assert_eq!(roots[0].stop(), Err(Error::State));
                        assert!(!roots[0].quiescent());
                    }
                    let mut wire = Wire::new();
                    input = [false; 2];
                    for (i, frames) in out.iter().enumerate() {
                        collect(frames, i, &mut wire);
                    }
                    for tx in wire {
                        if drop_ack && tx.0 == 1 && tx.1 == 0 && tx.2.get(27..29) == Some(&[1, 5]) {
                            if !dropped_ack {
                                dropped_ack = true;
                                continue;
                            }
                            repeated_ack |= adopted[1];
                        }
                        if tx.0 < 2 && tx.1 < 2 {
                            assert!(!input[tx.1]);
                            input[tx.1] = true;
                        }
                        publish_wire(cable, &tx, now).unwrap();
                    }
                    for root in &mut roots {
                        root.step(now, 16).unwrap();
                        root.dispatch(now, 8).unwrap();
                    }
                    if !early_checked
                        && leaves[1].capability_phase() == Some(CapabilityPhase::Confirmed)
                    {
                        assert_eq!(
                            roots[1].maintain(
                                RoutedReauthResolution::Adopt {
                                    predecessor: handles[1],
                                    successor: &mut leaves[1],
                                },
                                now
                            ),
                            Err(Error::State)
                        );
                        early_checked = true;
                    }
                    for (i, ready) in [left, right].into_iter().enumerate() {
                        if ready && !input[i] {
                            if i == 0 {
                                let b_addr = fixed_binding(1);
                                roots[0]
                                    .commands()
                                    .send(
                                        1,
                                        Destination {
                                            address: b_addr.address,
                                            binding: b_addr.generation,
                                        },
                                        b"old",
                                    )
                                    .unwrap();
                            }
                            let next = roots[i]
                                .maintain(
                                    RoutedReauthResolution::Adopt {
                                        predecessor: handles[i],
                                        successor: &mut leaves[i],
                                    },
                                    now,
                                )
                                .unwrap_or_else(|e| panic!("adopt side {i} at {now}: {e:?}"));
                            assert_ne!(next, handles[i]);
                            assert_eq!(leaves[i].phase(), PeerReauthPhase::HandedOff);
                            assert_eq!(
                                roots[i].maintain(Control::Fence(handles[i]), now),
                                Err(Error::NotFound)
                            );
                            adopted[i] = true;
                            adopted_handles[i] = next;
                            responder_first |= i == 1 && !adopted[0] && dropped_ack;
                            if i == 1 && hold_reply {
                                probe.armed.set(true);
                            }
                        }
                    }
                    if adopted == [true; 2] {
                        committed = Some(now);
                        break;
                    }
                }
                let now = committed.unwrap_or_else(|| {
                    panic!(
                        "no handoff: {:#?}",
                        leaves.each_ref().map(|r| (r.phase(), r.capability_phase()))
                    )
                });
                assert_eq!((am.slots[5].witness, bm.slots[4].witness), (2, 2));
                assert!(early_checked);
                if drop_ack {
                    assert!(dropped_ack && responder_first && repeated_ack);
                }
                if hold_reply {
                    let token = probe
                        .token
                        .get()
                        .expect("retained ACK has a physical holder");
                    if tail_end == TailEnd::Expire {
                        // 700 us was the original Reauth Capability lifetime; its TX is still
                        // submitted. The Driver cannot cancel, but the shared Link is healthy.
                        let expired = now + 900;
                        roots[2]
                            .commands()
                            .send(
                                1,
                                Destination {
                                    address: fixed_binding(1).address,
                                    binding: fixed_binding(1).generation,
                                },
                                b"age",
                            )
                            .unwrap();
                        hop_data(&mut roots, out, cable, expired..expired + 50);
                        assert!(br.0.borrow().iter().any(|s| &s.payload[..3] == b"age"));
                        assert!(!roots[1].quiescent());
                        cable[1]
                            .0
                            .tx_complete(token, TerminalOutcome::Success)
                            .unwrap();
                        roots[1].stop().unwrap();
                        roots[1].step(expired + 50, 32).unwrap();
                        assert!(roots[1].quiescent());
                        return;
                    }
                    if tail_end == TailEnd::Stop {
                        roots[1].stop().unwrap();
                    } else {
                        assert_eq!(
                            roots[1].maintain(Control::Fence(adopted_handles[1]), now),
                            Ok(false)
                        );
                    }
                    for t in now + 1..now + 6 {
                        roots[1]
                            .step(t, 16)
                            .expect("unknown tail cannot block the stop scheduler");
                        assert!(!roots[1].quiescent());
                        if tail_end == TailEnd::Fence {
                            assert_eq!(
                                roots[1].maintain(Control::Drained(adopted_handles[1]), t),
                                Ok(false)
                            );
                        }
                    }
                    cable[1]
                        .0
                        .tx_complete(token, TerminalOutcome::Success)
                        .unwrap();
                    for t in now + 6..now + 12 {
                        if roots[1].quiescent() {
                            break;
                        }
                        roots[1].step(t, 16).unwrap();
                    }
                    if tail_end == TailEnd::Stop {
                        assert!(roots[1].quiescent());
                    } else {
                        assert_eq!(
                            roots[1].maintain(Control::Drained(adopted_handles[1]), now + 12),
                            Ok(true)
                        );
                    }
                    return;
                }
                let b_before = br.0.borrow().len();
                publish_wire(cable, &old, now).unwrap();
                roots[0].commands().publish(pub_a, b"two").unwrap();
                let after = hop_data(&mut roots, out, cable, now + 1..now + 230);
                assert_eq!(
                    br.0.borrow().len(),
                    b_before + 1,
                    "old tagged frame and queued old-target command must not dispatch"
                );
                assert_eq!(&br.0.borrow().last().unwrap().payload[..3], b"two");
                assert_eq!(br.0.borrow().last().unwrap().origin_sequence, 1);
                assert_eq!(&cr.0.borrow().last().unwrap().payload[..3], b"two");
                assert_eq!(cr.0.borrow().last().unwrap().origin_sequence, 2);
                roots[1].commands().close_subscription(sub_b).unwrap();
                assert_eq!(roots[1].commands().subscription_quiescent(sub_b), Ok(true));
                roots[2].commands().close_subscription(sub_c).unwrap();
                assert_eq!(roots[2].commands().subscription_quiescent(sub_c), Ok(true));
                assert!(
                    after.iter().any(|(from, to, f)| *from == 1
                        && *to == 2
                        && f[0] == 0x61
                        && f.len() == 48)
                );
                assert!(
                    after.iter().any(|(from, to, f)| *from == 0
                        && *to == 1
                        && f.get(27..29) == Some(&[2, 1]))
                );
            });
        });
    });
}
