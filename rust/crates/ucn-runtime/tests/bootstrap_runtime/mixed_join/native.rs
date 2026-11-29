//! Two real Native roots joined by a raw byte cable, with independent local publication.
use super::*;
use reauth_test::{Signer, base, command};
use std::cell::{Cell, RefCell};
use std::collections::VecDeque;
use ucn_capability::{CapabilityConfig, CapabilityOwner, CapabilityRecord, PeerCapabilityRef};
use ucn_native::{
    Channel, CommandPort, Destination, Inbox, LifecycleStorage, NativeRoot, QueuePolicy, Sample,
    SampleHandler, SecurityMinimum, Source,
};
use ucn_routing::RouteConfig;
use ucn_runtime::{RoutedLinkReopen, TypeDescriptor, TypeMatchConfig, TypeMatchStorage};

// Frozen outputs of the .msg generator, not a recomputation by either runtime.
const MSG_UNSIGNED: &str = "687b3f090ca4430afc8ca5007d06b34b39759087bf5ab2738a267b6fabe959f0";
const MSG_SIGNED: &str = "54b3357999e3369b381b1abfd75fcb47978a562f9c10c4d7aba7be74bf1321ab";
const MSG_SCHEMA_ID: u32 = 0x5445_4d50;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(super) enum Case {
    Single,
    All,
    DenyC,
    DenyRust,
    RecoverC,
    RecoverRust,
    ExpireRust,
    FreshC,
    FreshRust,
    ReopenC,
    ReopenRust,
    Typed,
    TypedMismatch,
    TypedOneWay,
    TypedSmall,
}
impl Case {
    pub(super) const fn multi(self) -> bool {
        !matches!(self, Self::Single)
    }
    pub(super) const fn mode(self) -> &'static str {
        match self {
            Self::Single => "mixed-native",
            Self::All | Self::DenyRust | Self::RecoverRust | Self::ExpireRust => {
                "mixed-native-multi"
            }
            Self::DenyC => "mixed-native-multi-deny",
            Self::RecoverC => "mixed-native-multi-recover",
            Self::FreshC => "mixed-native-multi-fresh-denied",
            Self::FreshRust => "mixed-native-multi-fresh-accepted",
            Self::ReopenC => "mixed-native-multi-reopen-denied",
            Self::ReopenRust => "mixed-native-multi-reopen-accepted",
            Self::Typed | Self::TypedMismatch => "mixed-native-msg",
            Self::TypedOneWay => "mixed-native-msg-one-way",
            Self::TypedSmall => "mixed-native-msg-t32",
        }
    }
    const fn typed(self) -> bool {
        matches!(
            self,
            Self::Typed | Self::TypedMismatch | Self::TypedOneWay | Self::TypedSmall
        )
    }
    pub(super) const fn one_way(self) -> bool {
        matches!(self, Self::TypedOneWay)
    }
    pub(super) const fn small_class(self) -> bool {
        matches!(self, Self::TypedSmall)
    }
    const fn deny_c(self) -> bool {
        matches!(
            self,
            Self::DenyC | Self::RecoverC | Self::FreshC | Self::ReopenC
        )
    }
    const fn deny_rust(self) -> bool {
        matches!(
            self,
            Self::DenyRust
                | Self::RecoverRust
                | Self::ExpireRust
                | Self::FreshRust
                | Self::ReopenRust
        )
    }
    const fn recover(self) -> bool {
        self.fresh() || matches!(self, Self::RecoverC | Self::RecoverRust | Self::ExpireRust)
    }
    const fn fresh(self) -> bool {
        matches!(self, Self::FreshC | Self::FreshRust) || self.reopen()
    }
    const fn reopen(self) -> bool {
        matches!(self, Self::ReopenC | Self::ReopenRust)
    }
}
pub(super) fn multi_acl(
    mut acl: Vec<AclRule>,
    candidate: HandshakeCandidate,
    deny: bool,
) -> Vec<AclRule> {
    let service = ServiceId::new(2).unwrap();
    for direction in [AccessDirection::Inbound, AccessDirection::Outbound] {
        for fingerprint in [candidate.origin_fingerprint, candidate.hop_fingerprint] {
            if deny
                && direction == AccessDirection::Outbound
                && fingerprint == candidate.hop_fingerprint
            {
                continue;
            }
            acl.push(AclRule {
                peer_principal: candidate.peer.principal,
                peer_binding_generation: candidate.peer.generation,
                context_fingerprint: fingerprint,
                service,
                protocol_opcode: 0,
                direction,
            });
        }
    }
    acl
}

pub(super) fn initial_cache(
    capability: &CapabilityRuntime<'_, FRAME>,
    peer: JournalPeer,
    security: &SecurityOwner<'_, 2, 8>,
    adapter: &Adapter<'_, FRAME>,
    local: CapabilityRecord,
) -> (CapabilityOwner<1>, PeerCapabilityRef) {
    let mut caps = CapabilityOwner::new(CapabilityConfig {
        runtime_instance: 1,
        security_owner_instance: 8,
        realm: realm(),
        local_record: local,
        capability_lease_us: 100_000,
        discovery_lease_us: 100_000,
    })
    .unwrap();
    let reference = capability
        .seed_native_cache(peer, security, adapter, &mut caps)
        .unwrap();
    (caps, reference)
}

struct Capture(&'static RefCell<VecDeque<Vec<u8>>>);
impl TxDriver for Capture {
    fn submit(&mut self, _: LinkHandle, packet: &[u8], _: TxToken) -> DriverSubmit {
        self.0.borrow_mut().push_back(packet.to_vec());
        DriverSubmit::Complete(TerminalOutcome::Success)
    }
    fn cancel(&mut self, _: TxToken) -> DriverCancel {
        DriverCancel::Unknown
    }
}
impl PeerTxDriver for Capture {
    fn submit_peer(
        &mut self,
        link: LinkHandle,
        locator: u32,
        raw: &[u8],
        token: TxToken,
    ) -> DriverSubmit {
        assert_eq!(locator, 77);
        self.submit(link, raw, token)
    }
}
struct Delivery([u8; 16], RefCell<Vec<Sample>>);
impl SampleHandler for Delivery {
    fn receive(&self, sample: &Sample, _: &dyn CommandPort) {
        if !sample.local {
            assert_eq!(sample.principal, Some(self.0));
            assert_eq!(sample.protection, Some(SecurityMinimum::OriginAuth));
            self.1.borrow_mut().push(*sample);
        }
    }
}
struct Origin(u32);
impl OriginSequenceOwner for Origin {
    fn preview(&self) -> Result<OriginSequence> {
        OriginSequence::new(self.0)
    }
    fn burn(&mut self, value: OriginSequence) -> Result<()> {
        assert_eq!(value.get(), self.0);
        self.0 += 1;
        Ok(())
    }
}
struct Counters(Vec<(SessionHandle, Counter, Hop, Origin)>);
impl PeerCounterBank for Counters {
    fn counters(
        &mut self,
        h: SessionHandle,
    ) -> Result<(&mut dyn C0TransactionOwner, &mut dyn HopSequenceOwner)> {
        let v = self
            .0
            .iter_mut()
            .find(|e| e.0 == h)
            .ok_or(Error::NotFound)?;
        Ok((&mut v.1, &mut v.2))
    }
}
impl RoutedCounterBank for Counters {
    fn origin(&mut self, h: SessionHandle) -> Result<&mut dyn OriginSequenceOwner> {
        Ok(&mut self
            .0
            .iter_mut()
            .find(|e| e.0 == h)
            .ok_or(Error::NotFound)?
            .3)
    }
}

struct CableRow {
    generation: u32,
    generations: [u32; 2],
    fence: u8,
    rejection: i32,
    durable: [u64; 2],
    link_generation: u32,
    delivered: [Vec<u8>; 2],
    frame: Vec<u8>,
}
fn tick(c: &mut CPeer, now: u64, outgoing: Option<&[u8]>, case: Case) -> CableRow {
    c.send(now, outgoing);
    let row = c.line();
    let f = row.split_whitespace().collect::<Vec<_>>();
    assert_eq!(
        f.len(),
        if case.reopen() {
            11
        } else if case.fresh() {
            10
        } else if case.multi() {
            8
        } else {
            5
        },
        "{row}"
    );
    assert_eq!(f[0], "NSTEP", "{row}");
    let generation = f[1].parse().unwrap();
    if case.multi() {
        let second = f[2].parse().unwrap();
        let fence = f[3].parse().unwrap();
        assert_eq!(generation, second, "t={now}, partial Native switch: {row}");
        assert!(
            matches!(fence, 0 | 3),
            "t={now}, partial Native fence: {row}"
        );
        CableRow {
            generation,
            generations: [generation, second],
            fence,
            rejection: f[7].parse().unwrap(),
            durable: if case.fresh() {
                [f[8].parse().unwrap(), f[9].parse().unwrap()]
            } else {
                [0, 0]
            },
            link_generation: if case.reopen() {
                f[10].parse().unwrap()
            } else {
                0
            },
            delivered: [unhex(f[4]), unhex(f[5])],
            frame: decode_carrier_hex(f[6]),
        }
    } else {
        CableRow {
            generation,
            generations: [generation; 2],
            fence: f[2].parse().unwrap(),
            rejection: 0,
            durable: [0, 0],
            link_generation: 0,
            delivered: [unhex(f[3]), vec![]],
            frame: decode_carrier_hex(f[4]),
        }
    }
}
fn is_data(frame: &[u8]) -> bool {
    frame.first() == Some(&0x61)
}
fn is_type_control(frame: &[u8], case: Case) -> bool {
    case.typed() && is_data(frame) && frame.get(7..9) == Some(&[0, 2])
}

fn type_control_kind(frame: &[u8], generation: u32) -> u8 {
    assert_eq!(
        frame.len(),
        101,
        "only the private control frame has 56 B body"
    );
    assert_eq!(frame[1] >> 6, 2, "match control must be Q2");
    assert_eq!(frame[13], 1);
    assert_eq!(&frame[15..17], &[0, 1], "protected business Service");
    assert_eq!(&frame[17..21], &MSG_SCHEMA_ID.to_be_bytes());
    assert_eq!(&frame[21..25], &[0, 1, 0, 4], "Revision 1 and 4 B body");
    assert_eq!(&frame[25..29], &generation.to_be_bytes());
    frame[14]
}
fn type_test_packet(c: &mut CPeer, command: char, now: u64) -> Vec<u8> {
    writeln!(c.input, "{command} {now}").unwrap();
    c.input.flush().unwrap();
    let line = c.line();
    decode_carrier_hex(line.strip_prefix("TESTPACKET ").unwrap().trim())
}

/// The cable delays/drops authenticated frames only; it supplies no type facts.
fn exchange_type_control(
    c: &mut CPeer,
    now: &mut u64,
    case: Case,
    generation: u32,
    drop_first: bool,
    outbox: &RefCell<VecDeque<Vec<u8>>>,
    mut rust_tick: impl FnMut(u64, &[u8]),
) -> [Vec<u8>; 2] {
    let mut held: [Vec<u8>; 2] = [Vec::new(), Vec::new()];
    let mut receipts = [0, 0];
    let want = if case == Case::TypedMismatch { 3 } else { 2 };
    let expected = if case.one_way() { [want, 0] } else { [want; 2] };
    for _ in 0..900 {
        *now += 10;
        let outgoing = outbox.borrow_mut().pop_front();
        let mut to_c = outgoing.as_deref();
        if let Some(f) = to_c.filter(|f| is_data(f)) {
            assert!(is_type_control(f, case), "pre-match business escaped Rust");
            let kind = type_control_kind(f, generation);
            if kind == 1 {
                assert_eq!(
                    &f[37..69],
                    &unhex(if case == Case::TypedMismatch {
                        MSG_SIGNED
                    } else {
                        MSG_UNSIGNED
                    })
                );
            }
            if kind == 2 && drop_first && held[0].is_empty() {
                held[0] = f.to_vec();
                to_c = None;
            } else if kind != 1 {
                assert_eq!(kind, want);
                if !held[0].is_empty() {
                    assert_ne!(
                        &f[9..13],
                        &held[0][9..13],
                        "retry needs fresh Origin Sequence"
                    );
                    assert_eq!(&f[13..69], &held[0][13..69], "retry body changed");
                }
                receipts[0] = kind;
            }
        }
        let row = tick(c, *now, to_c, case);
        assert_eq!((row.generations, row.fence), ([generation; 2], 0));
        assert!(row.delivered.iter().all(Vec::is_empty));
        let mut to_rust = row.frame.as_slice();
        if is_data(to_rust) {
            assert!(
                is_type_control(to_rust, case),
                "pre-match business escaped C"
            );
            let kind = type_control_kind(to_rust, generation);
            if kind == 1 {
                assert_eq!(&to_rust[37..69], &unhex(MSG_UNSIGNED));
            }
            if kind == 2 && drop_first && held[1].is_empty() {
                held[1].clone_from(&row.frame);
                to_rust = &[];
            } else if kind != 1 {
                assert_eq!(kind, want);
                if !held[1].is_empty() {
                    assert_ne!(
                        &to_rust[9..13],
                        &held[1][9..13],
                        "retry needs fresh Origin Sequence"
                    );
                    assert_eq!(&to_rust[13..69], &held[1][13..69], "retry body changed");
                }
                receipts[1] = kind;
            }
        }
        rust_tick(*now, to_rust);
        if receipts == expected && outbox.borrow().is_empty() {
            return held;
        }
    }
    panic!("private C↔Rust control did not settle: {receipts:?}, expected {want}");
}
fn data_service_index(frame: &[u8]) -> Option<usize> {
    if !is_data(frame) {
        return None;
    }
    assert_eq!(frame.len(), 49);
    match &frame[7..9] {
        [0, 1] => Some(0),
        [0, 2] => Some(1),
        bytes => panic!("unexpected Native data service {bytes:?}"),
    }
}
fn business_index(frame: &[u8], case: Case) -> Option<usize> {
    if is_type_control(frame, case) {
        None
    } else {
        data_service_index(frame)
    }
}
fn is_ack_end(frame: &[u8]) -> bool {
    frame.get(27..29) == Some(&[1, 5])
        || (frame.get(27..31) == Some(&[1, 8, 1, 5]) && frame.get(33) == Some(&1))
}

#[allow(clippy::too_many_arguments, clippy::too_many_lines)] // One raw-cable run, with independent local owners.
pub(super) fn exercise(
    c: &mut CPeer,
    config: BootstrapConfig<'static>,
    identity: IdentityOwner<'static, 2>,
    parents: [BindingHandle; 2],
    store: &mut MediaOwner<'_>,
    flash: &mut Media,
    security: SecurityOwner<'static, 2, 8>,
    ingress: &'static Ingress<FRAME>,
    mut adapter: Adapter<'static, FRAME>,
    crypto: MixedCrypto,
    caps: CapabilityOwner<1>,
    cap: PeerCapabilityRef,
    peer: JournalPeer,
    c0: Counter,
    hop: Hop,
    initiator: bool,
    mut now: u64,
    case: Case,
) {
    let live_link = Cell::new(config.link);
    let local_capability = caps.local().0;
    let service = ServiceId::new(1).unwrap();
    let identity = &*Box::leak(Box::new(identity));
    adapter.try_set_rx_enabled(false).unwrap();
    let adapter = Box::leak(Box::new(adapter));
    let security = Box::leak(Box::new(security));
    let caps = Box::leak(Box::new(caps));
    let endpoint_count = if case.multi() { 2 } else { 1 };
    let service_count = if case.typed() { 1 } else { endpoint_count };
    let mut routed = RoutedNode::<1, 12, 6, 2, 2, FRAME, 2, 4, 8, 2>::new(
        RouteRuntimeConfig {
            owner: 81,
            realm: realm(),
            width: AddressWidth::A1,
            service,
            lifetime_us: 30_000,
            retry_us: 1000,
            max_attempts: 8,
        },
        RouteConfig {
            owner_instance: 82,
            realm: realm(),
            address_width: AddressWidth::A1,
            local: peer.facts.local,
            local_session_generation: PeerSessionGeneration::new(1).unwrap(),
            discovery_lifetime_us: 30_000,
            discovery_retry_us: 1000,
            discovery_max_attempts: 8,
            reverse_lifetime_us: 30_000,
            route_lifetime_us: 30_000,
            maximum_hops: HopLimit::new(8).unwrap(),
        },
        now,
        DatagramConfig {
            lifetime_us: 30_000,
            max_hops: HopLimit::new(4).unwrap(),
            required_capability_bits: 0,
        },
        config.gate,
    )
    .unwrap();
    let mut predecessor = routed
        .register_neighbor(
            peer, parents, identity, security, caps, cap, adapter, 1, 77, now,
        )
        .unwrap();
    let endpoints: Vec<_> = (1..=endpoint_count)
        .map(|number| RoutedNativeEndpoint {
            endpoint: routed
                .register_endpoint(
                    peer.session,
                    peer.facts,
                    peer.fingerprint,
                    parents,
                    DatagramEndpointPolicy {
                        service: ServiceId::new(u16::try_from(number).unwrap()).unwrap(),
                        traffic_ceiling: TrafficClass::Q1,
                        max_payload_bytes: if case.typed() && number == 2 { 56 } else { 4 },
                    },
                    identity,
                    security,
                    now,
                )
                .unwrap(),
            principal_digest: 2,
        })
        .collect();
    let outbox = &*Box::leak(Box::new(RefCell::new(VecDeque::new())));
    let backend = NativeRoutedBackend::new(
        Box::leak(Box::new(routed)),
        NativeRoutedResources {
            identity,
            security,
            capabilities: caps,
            adapter,
            crypto: Box::leak(Box::new(crypto)),
            counters: Box::leak(Box::new(Counters(vec![(peer.session, c0, hop, Origin(1))]))),
            driver: Box::leak(Box::new(Capture(outbox))),
            scratch: Box::leak(Box::new(SecurityPacketWorkspace::<192>::new())),
        },
        &endpoints,
        1,
        now,
    )
    .unwrap()
    .with_native_retry(Box::leak(Box::new(NativeRetryStorage::new())))
    .unwrap();
    let backend = if case.typed() {
        let fingerprint = unhex(if case == Case::TypedMismatch {
            MSG_SIGNED
        } else {
            MSG_UNSIGNED
        })
        .try_into()
        .unwrap();
        let typed = backend.with_type_match(Box::leak(Box::new([TypeMatchStorage::new(
            TypeMatchConfig {
                data: endpoints[0].endpoint,
                control: endpoints[1].endpoint,
                descriptor: TypeDescriptor {
                    schema_id: MSG_SCHEMA_ID,
                    revision: 1,
                    payload_bytes: 4,
                    fingerprint,
                },
                transmit: !case.one_way(),
                receive: true,
                transaction_id: 1,
                attempts: 32,
                retry_us: 300,
                timeout_us: 15000,
            },
        )])));
        if case.small_class() {
            assert!(matches!(typed, Err(Error::Policy)));
            command(c, 'H', now, "M6_TOO_SMALL");
            return;
        }
        typed.unwrap()
    } else {
        backend
    };
    let inbox = Box::leak(Box::new(Inbox::<4>::new()));
    let mut channel = Channel {
        id: 1,
        service,
        schema_id: if case.typed() { MSG_SCHEMA_ID } else { 1 },
        schema_revision: 1,
        payload_bytes: 4,
        traffic_class: TrafficClass::Q1,
        queue: QueuePolicy::Fifo,
        security: SecurityMinimum::OriginAuth,
        max_local_age_us: 30_000,
        sources: [None; 16],
        targets: [None; 8],
    };
    channel.sources[0] = Some(Source {
        address: peer.facts.peer.address,
        binding: peer.facts.peer.generation,
        principal_digest: 2,
    });
    channel.sources[1] = Some(Source {
        address: peer.facts.local.address,
        binding: peer.facts.local.generation,
        principal_digest: 1,
    });
    channel.targets[0] = Some(Destination {
        address: peer.facts.peer.address,
        binding: peer.facts.peer.generation,
    });
    if case.one_way() {
        channel.targets[0] = None;
        channel.sources[1] = None;
    }
    let mut second = channel;
    second.id = 2;
    second.service = ServiceId::new(2).unwrap();
    let channels = [channel, second];
    let mut root = NativeRoot::new_typed(
        Box::leak(Box::new(backend)),
        inbox,
        91,
        &channels[..service_count],
    )
    .unwrap();
    root.enable_lifecycle(Box::leak(Box::new(LifecycleStorage::new())))
        .unwrap();
    let delivery: [&'static Delivery; 2] = core::array::from_fn(|_| {
        let handler = Box::leak(Box::new(Delivery(
            peer.facts.peer.principal,
            RefCell::new(Vec::new()),
        )));
        &*handler
    });
    let subs: Vec<_> = channels[..service_count]
        .iter()
        .enumerate()
        .map(|(i, c)| inbox.subscribe(c.id, delivery[i]).unwrap())
        .collect();
    let publishers: Vec<_> = channels[..service_count]
        .iter()
        .map(|c| inbox.publisher(c.id).unwrap())
        .collect();
    root.start(now).unwrap();
    command(c, 'H', now, "NATIVE");
    let temperature = [0x09, 0xe6, 0x01, 0xa5];
    let early = [0x09, 0xe8, 0x02, 0xa5];
    let late_control = if case.typed() {
        if !case.one_way() {
            assert_eq!(inbox.publish(publishers[0], &early), Err(Error::Access));
        }
        command(c, 'M', now, "UNMATCHED");
        let held = exchange_type_control(
            c,
            &mut now,
            case,
            1,
            case == Case::Typed,
            outbox,
            |t, incoming| {
                if !incoming.is_empty() {
                    publish(ingress, live_link.get(), incoming, t, 77);
                }
                root.step(t, 16).unwrap();
                root.dispatch(t, 8).unwrap();
                assert!(delivery[0].1.borrow().is_empty());
            },
        );
        if case.one_way() {
            command(c, 'P', now, "PUBLISHED");
            for _ in 0..100 {
                now += 10;
                let row = tick(c, now, None, case);
                assert!(row.delivered.iter().all(Vec::is_empty));
                if !row.frame.is_empty() {
                    publish(ingress, live_link.get(), &row.frame, now, 77);
                }
                root.step(now, 16).unwrap();
                root.dispatch(now, 8).unwrap();
                if let Some(sample) = delivery[0].1.borrow().first() {
                    assert_eq!(&sample.payload[..4], &temperature);
                    return;
                }
            }
            panic!("the explicitly allowed C → Rust business direction did not deliver");
        }
        if case == Case::TypedMismatch {
            command(c, 'M', now, "UNMATCHED");
            assert_eq!(inbox.publish(publishers[0], &early), Err(Error::Access));
            // The real current Security context can authenticate this frame,
            // but it cannot confer a type match on its 4-byte payload.
            let raw = type_test_packet(c, 'Y', now);
            assert_eq!(data_service_index(&raw), Some(0));
            assert_eq!(&raw[13..17], &temperature);
            now += 10;
            publish(ingress, live_link.get(), &raw, now, 77);
            root.step(now, 16).unwrap();
            root.dispatch(now, 8).unwrap();
            assert!(delivery[0].1.borrow().is_empty());
            return;
        }
        assert!(held.iter().all(|f| f.len() == 101));
        held
    } else {
        [Vec::new(), Vec::new()]
    };
    let exchange = |c: &mut CPeer,
                    root: &mut NativeRoot<4, _>,
                    now: &mut u64,
                    business: [&[u8; 4]; 2],
                    generation| {
        command(c, 'P', *now, "PUBLISHED");
        for (i, h) in publishers.iter().enumerate() {
            inbox.publish(*h, business[i]).unwrap();
        }
        let mut old: [[Vec<u8>; 2]; 2] =
            core::array::from_fn(|_| core::array::from_fn(|_| Vec::new()));
        let mut saw_c_delivery = [false; 2];
        let before = [delivery[0].1.borrow().len(), delivery[1].1.borrow().len()];
        for _ in 0..400 {
            *now += 10;
            let outgoing = outbox.borrow_mut().pop_front();
            if let Some(f) = outgoing.as_deref() {
                if let Some(i) = business_index(f, case) {
                    old[0][i] = f.to_vec();
                }
            }
            let row = tick(c, *now, outgoing.as_deref(), case);
            assert_eq!(row.generation, generation);
            assert_eq!((row.fence, row.rejection), (0, 0));
            for (i, message) in row.delivered.iter().enumerate() {
                if !message.is_empty() {
                    assert_eq!(message, business[i]);
                    assert!(!saw_c_delivery[i]);
                    saw_c_delivery[i] = true;
                }
            }
            if !row.frame.is_empty() {
                if let Some(i) = business_index(&row.frame, case) {
                    old[1][i].clone_from(&row.frame);
                }
                publish(ingress, live_link.get(), &row.frame, *now, 77);
            }
            root.step(*now, 16).unwrap();
            root.dispatch(*now, 8).unwrap();
            if saw_c_delivery[..service_count].iter().all(|v| *v)
                && (0..service_count).all(|i| delivery[i].1.borrow().len() > before[i])
                && old
                    .iter()
                    .all(|batch| batch[..service_count].iter().all(|f| !f.is_empty()))
                && outbox.borrow().is_empty()
            {
                for i in 0..service_count {
                    assert_eq!(delivery[i].1.borrow().len(), before[i] + 1);
                    let s = *delivery[i].1.borrow().last().unwrap();
                    assert_eq!(
                        &s.payload[..4],
                        if case.typed() {
                            &temperature
                        } else if i == 0 {
                            b"c->r"
                        } else {
                            b"c=>r"
                        }
                    );
                }
                for direction in &old {
                    let mut seqs = direction[..service_count]
                        .iter()
                        .map(|f| u32::from_be_bytes(f[9..13].try_into().unwrap()))
                        .collect::<Vec<_>>();
                    seqs.sort_unstable();
                    if case.typed() {
                        assert!(seqs[0] > 1, "data shares real Origin counter with control");
                    } else {
                        assert_eq!(
                            seqs,
                            if service_count == 1 {
                                vec![1]
                            } else {
                                vec![1, 2]
                            }
                        );
                    }
                }
                return old;
            }
        }
        panic!(
            "business did not resume: C={saw_c_delivery:?}, Rust samples={:?}, wire sizes={:?}, generation {generation}, case={case:?}",
            delivery.map(|h| h.1.borrow().len()),
            old.map(|wire| wire.map(|f| f.len()))
        );
    };
    let delivered_old = exchange(
        c,
        &mut root,
        &mut now,
        [if case.typed() { &early } else { b"pre1" }, b"pre2"],
        1,
    );
    // Capture real successors to the first old business frames without delivering them.
    // A plain duplicate-replay rejection cannot satisfy the post-cutover assertion.
    command(c, 'P', now, "PUBLISHED");
    for h in &publishers {
        inbox.publish(*h, b"late").unwrap();
    }
    let mut old: [[Vec<u8>; 2]; 2] = core::array::from_fn(|_| core::array::from_fn(|_| Vec::new()));
    for _ in 0..100 {
        now += 10;
        let outgoing = outbox.borrow_mut().pop_front();
        let mut to_c = outgoing.as_deref();
        if let Some(f) = to_c {
            if let Some(i) = business_index(f, case) {
                old[0][i] = f.to_vec();
                to_c = None;
            }
        }
        let row = tick(c, now, to_c, case);
        assert!(row.delivered.iter().all(Vec::is_empty) && row.generation == 1);
        if let Some(i) = business_index(&row.frame, case) {
            old[1][i] = row.frame;
        } else if !row.frame.is_empty() {
            publish(ingress, live_link.get(), &row.frame, now, 77);
        }
        root.step(now, 16).unwrap();
        root.dispatch(now, 8).unwrap();
        if old
            .iter()
            .all(|batch| batch[..service_count].iter().all(|f| !f.is_empty()))
        {
            break;
        }
    }
    for handler in &delivery[..service_count] {
        assert_eq!(handler.1.borrow().len(), 1);
    }
    for (stale, delivered) in old.iter().zip(delivered_old) {
        for (s, d) in stale[..service_count].iter().zip(delivered) {
            assert_eq!(s.len(), 49);
            assert_ne!(*s, d);
        }
    }
    now += 20;
    if case.reopen() {
        assert!(
            root.maintain(
                RoutedLinkReopen {
                    predecessor,
                    new_instance_generation: config.link.instance_generation() + 1,
                    mtu: local_capability.link.link_frame_mtu as usize,
                },
                now
            )
            .is_err(),
            "a live application group must not let the link reopen"
        );
    }
    root.maintain(RoutedPeerControl::Fence(predecessor), now)
        .unwrap();
    for _ in 0..40 {
        if root
            .maintain(RoutedPeerControl::Drained(predecessor), now)
            .unwrap()
        {
            break;
        }
        now += 10;
        let outbound = outbox.borrow_mut().pop_front();
        let row = tick(c, now, outbound.as_deref(), case);
        assert_eq!(row.generation, 1);
        if !row.frame.is_empty() {
            publish(ingress, live_link.get(), &row.frame, now, 77);
        }
        root.step(now, 16).unwrap();
    }
    assert!(
        root.maintain(RoutedPeerControl::Drained(predecessor), now)
            .unwrap()
    );
    let start_leaf = |root: &mut NativeRoot<4, _>, predecessor, media_base, now, fresh| {
        root.maintain(
            RoutedReauthVisit {
                predecessor,
                visit: |io: RoutedReauthIo<
                    '_,
                    'static,
                    'static,
                    'static,
                    Capture,
                    MixedCrypto,
                    Counters,
                    2,
                    2,
                    8,
                    2,
                    1,
                    1,
                    FRAME,
                    192,
                >,
                        t| {
                    io.adapter.try_set_rx_enabled(false)?;
                    let mut leaf = PeerReauthRuntime::new(
                        BootstrapConfig {
                            owner: 30,
                            lifetime_us: 100_000,
                            retry_us: 100,
                            max_attempts: 200,
                            link: live_link.get(),
                            ..config
                        },
                        PeerReauthPolicy {
                            initiator,
                            nonce: if fresh { 0x902 } else { 0x901 },
                            transaction: if initiator {
                                if fresh { 102 } else { 101 }
                            } else {
                                0
                            },
                            peer_discriminator: 77,
                            proof_bytes: 32,
                            generation: 1,
                            session_lifetime_us: if case.fresh() && !fresh {
                                110_000
                            } else {
                                1_000_000
                            },
                        },
                        io.adapter,
                        io.identity,
                        parents[0],
                        parents[1],
                        io.security,
                        media_base,
                        t,
                    )?;
                    io.adapter.try_set_rx_enabled(true)?;
                    leaf.enable_capability(ReauthCapabilityConfig {
                        owner: 52,
                        local: io.local_capability,
                        requirements: capability_join::requirements(),
                        service,
                        lifetime_us: 100_000,
                        retry_us: 1000,
                        max_attempts: 64,
                        capability_lease_us: 100_000,
                        discovery_lease_us: 100_000,
                    })?;
                    if initiator {
                        leaf.start(io.adapter, &mut Signer, t)?;
                    }
                    Ok(leaf)
                },
            },
            now,
        )
        .unwrap()
    };
    let mut begin = now;
    command(c, 'B', begin, "REAUTH");
    let mut leaf = start_leaf(&mut root, predecessor, base(store, begin), begin, false);
    let mut committed = false;
    let mut adopted = None;
    let mut fresh = false;
    let mut expired_c1: [Vec<u8>; 2] = core::array::from_fn(|_| Vec::new());
    let mut saw_split = false;
    let mut dropped = false;
    let mut repeated = false;
    let mut select_after_split = false;
    let mut previous_c_generation = 1;
    let mut rejected = false;
    let mut repair_after = None;
    let mut repaired = false;
    let mut repair_rules = None;
    let inject_loss = matches!(case, Case::Single | Case::All);
    let mut timeline = Vec::new();
    for _ in 0..2800 {
        now += 10;
        if !repaired && repair_after.is_some_and(|time| now >= time) {
            if case.fresh() {
                // Capture both real Service frames from the side already using Session 2.
                // Never deliver them to the lagging endpoint until Session 3 is active.
                assert_eq!(committed, case.deny_c());
                if committed {
                    for h in &publishers {
                        inbox.publish(*h, b"gen2").unwrap();
                    }
                } else {
                    command(c, 'P', now, "PUBLISHED");
                }
                for _ in 0..40 {
                    now += 10;
                    let outbound = outbox.borrow_mut().pop_front();
                    let row = tick(c, now, None, case);
                    assert_eq!(row.durable, [2, 2]);
                    assert!(row.delivered.iter().all(Vec::is_empty));
                    let packet = if committed {
                        outbound.as_deref().unwrap_or(&[])
                    } else {
                        &row.frame
                    };
                    if let Some(i) = data_service_index(packet) {
                        expired_c1[i] = packet.to_vec();
                    }
                    root.step(now, 12).unwrap();
                    if expired_c1.iter().all(|w| !w.is_empty()) {
                        break;
                    }
                }
                assert!(expired_c1.iter().all(|w| w.len() == 49));
                now += 120_000;
                if committed {
                    predecessor =
                        adopted.expect("the early adopter has a real current registration");
                    root.maintain(RoutedPeerControl::Fence(predecessor), now)
                        .unwrap();
                    for _ in 0..24 {
                        root.step(now, 12).unwrap();
                        now += 1;
                    }
                } else {
                    assert!(
                        root.maintain(
                            RoutedReauthResolution::RepairDataAcl {
                                predecessor,
                                successor: &mut leaf,
                                rules: repair_rules.unwrap(),
                            },
                            now
                        )
                        .is_err()
                    );
                    let mut retired = false;
                    for _ in 0..32 {
                        match root.maintain(
                            RoutedReauthResolution::ExpirePending {
                                predecessor,
                                leaf: &mut leaf,
                            },
                            now,
                        ) {
                            Ok(h) => {
                                assert_eq!(h, predecessor);
                                retired = true;
                                break;
                            }
                            Err(Error::State) => now += 1,
                            Err(e) => panic!("expire pending Rust: {e:?}"),
                        }
                    }
                    assert!(retired);
                }
                assert_eq!(flash.slots[2].witness, 2);
                assert!(
                    root.maintain(RoutedPeerControl::Drained(predecessor), now)
                        .unwrap()
                );
                assert!(outbox.borrow().iter().all(|wire| !is_data(wire)));
                if case.reopen() {
                    let old_link = live_link.get();
                    let next = root
                        .maintain(
                            RoutedLinkReopen {
                                predecessor,
                                new_instance_generation: old_link.instance_generation() + 1,
                                mtu: local_capability.link.link_frame_mtu as usize,
                            },
                            now,
                        )
                        .expect("exact drained peer and newer Link generation");
                    assert_eq!(next.slot(), old_link.slot());
                    assert_eq!(
                        next.instance_generation(),
                        old_link.instance_generation() + 1
                    );
                    assert!(
                        ingress
                            .rx_publish(
                                old_link,
                                &old[1][0],
                                RxMeta {
                                    timestamp_us: now,
                                    sender_discriminator: 77,
                                }
                            )
                            .is_err(),
                        "old physical handle must not publish to the replacement link"
                    );
                    live_link.set(next);
                }
                command(c, 'G', now, "RESTARTING");
                begin = now;
                leaf = start_leaf(&mut root, predecessor, base(store, begin), begin, true);
                committed = false;
                fresh = true;
            } else if case.deny_c() {
                assert!(committed && previous_c_generation == 1);
                command(c, 'F', now, "REPAIRED");
            } else {
                assert!(!committed && previous_c_generation == 2);
                let rules: &'static [AclRule] = repair_rules.unwrap();
                if case == Case::ExpireRust {
                    assert_eq!(
                        root.maintain(
                            RoutedReauthResolution::ExpirePending {
                                predecessor,
                                leaf: &mut leaf,
                            },
                            now
                        ),
                        Err(Error::State)
                    );
                    let late = now + 100_001;
                    assert!(
                        root.maintain(
                            RoutedReauthResolution::RepairDataAcl {
                                predecessor,
                                successor: &mut leaf,
                                rules,
                            },
                            late
                        )
                        .is_err()
                    );
                    assert!(
                        root.maintain(
                            RoutedReauthResolution::Adopt {
                                predecessor,
                                successor: &mut leaf,
                            },
                            late
                        )
                        .is_err()
                    );
                    assert!(
                        root.maintain(
                            RoutedReauthResolution::RepairDataAcl {
                                predecessor,
                                successor: &mut leaf,
                                rules,
                            },
                            now
                        )
                        .is_err()
                    );
                    assert_eq!(leaf.phase(), PeerReauthPhase::Established);
                    assert_eq!(flash.slots[2].witness, 2);
                    assert!(delivery.iter().all(|handler| handler.1.borrow().len() == 1));
                    publish(ingress, config.link, &old[1][0], late, 88);
                    assert_eq!(
                        root.maintain(
                            RoutedReauthResolution::ExpirePending {
                                predecessor,
                                leaf: &mut leaf,
                            },
                            late
                        ),
                        Err(Error::State)
                    ); // documented partial, one retirement slice
                    let visit: Result<()> = root.maintain(
                        RoutedReauthVisit {
                            predecessor,
                            visit: |_: RoutedReauthIo<
                                '_,
                                'static,
                                'static,
                                'static,
                                Capture,
                                MixedCrypto,
                                Counters,
                                2,
                                2,
                                8,
                                2,
                                1,
                                1,
                                FRAME,
                                192,
                            >,
                                    _| {
                                panic!("generic Reauth visit must not enter the expiry-only lane")
                            },
                        },
                        late,
                    );
                    assert_eq!(visit, Err(Error::State));
                    let result = (0..32).find_map(|i| {
                        match root.maintain(
                            RoutedReauthResolution::ExpirePending {
                                predecessor,
                                leaf: &mut leaf,
                            },
                            late + i,
                        ) {
                            Ok(h) => Some(h),
                            Err(Error::State) => None,
                            Err(e) => panic!("expired staged retirement: {e:?}"),
                        }
                    });
                    assert_eq!(result, Some(predecessor));
                    assert_eq!(leaf.phase(), PeerReauthPhase::Stopped);
                    assert_eq!(flash.slots[2].witness, 2);
                    root.maintain(
                        RoutedReauthVisit {
                            predecessor,
                            visit: |io: RoutedReauthIo<
                                '_,
                                'static,
                                'static,
                                'static,
                                Capture,
                                MixedCrypto,
                                Counters,
                                2,
                                2,
                                8,
                                2,
                                1,
                                1,
                                FRAME,
                                192,
                            >,
                                    _| {
                                let mut raw = [0; FRAME];
                                let retained =
                                    io.adapter.rx_claim_from(&mut raw, config.link, 88)?;
                                assert_eq!(&raw[..retained.frame_bytes], old[1][0].as_slice());
                                io.adapter.rx_retire(retained.token)
                            },
                        },
                        late + 32,
                    )
                    .unwrap();
                    return;
                }
                for invalid in 0..4 {
                    let mut wrong = rules.to_vec();
                    match invalid {
                        0 => wrong.last_mut().unwrap().service = ServiceId::new(99).unwrap(),
                        1 => wrong.last_mut().unwrap().protocol_opcode = 0x0101,
                        2 => wrong.swap(0, 1),
                        _ => *wrong.last_mut().unwrap() = rules[rules.len() - 2],
                    }
                    let wrong = Box::leak(wrong.into_boxed_slice());
                    assert_eq!(
                        root.maintain(
                            RoutedReauthResolution::RepairDataAcl {
                                predecessor,
                                successor: &mut leaf,
                                rules: wrong,
                            },
                            now
                        ),
                        Err(Error::Argument)
                    );
                }
                assert_eq!(
                    root.maintain(
                        RoutedReauthResolution::Adopt {
                            predecessor,
                            successor: &mut leaf,
                        },
                        now
                    ),
                    Err(Error::Access)
                );
                assert_eq!(
                    root.maintain(
                        RoutedReauthResolution::RepairDataAcl {
                            predecessor,
                            successor: &mut leaf,
                            rules,
                        },
                        now
                    ),
                    Ok(predecessor)
                );
                assert_eq!(
                    root.maintain(
                        RoutedReauthResolution::RepairDataAcl {
                            predecessor,
                            successor: &mut leaf,
                            rules,
                        },
                        now
                    ),
                    Err(Error::State)
                );
                assert_eq!(flash.slots[2].witness, 2);
            }
            repaired = true;
        }
        let outgoing = outbox.borrow_mut().pop_front();
        let cut = inject_loss && !initiator && outgoing.as_deref().is_some_and(is_ack_end);
        if cut && dropped {
            repeated |= committed && select_after_split;
        }
        if initiator
            && dropped
            && previous_c_generation == 2
            && !committed
            && outgoing
                .as_ref()
                .is_some_and(|f| f.get(27..29) == Some(&[1, 4]))
        {
            select_after_split = true;
        }
        let row = tick(
            c,
            now,
            if cut && !dropped {
                None
            } else {
                outgoing.as_deref().filter(|f| !is_type_control(f, case))
            },
            case,
        );
        if row.rejection != 0 {
            assert!(case.deny_c() && !rejected);
            assert_eq!((row.rejection, row.generations, row.fence), (-7, [1, 1], 3));
            rejected = true;
            if !case.recover() {
                let next = tick(c, now + 1, Some(&old[0][0]), case);
                assert_eq!((next.generations, next.fence), ([1, 1], 3));
                assert!(next.delivered.iter().all(Vec::is_empty));
                break;
            }
        }
        dropped |= cut;
        let cut = inject_loss && initiator && is_ack_end(&row.frame);
        if cut && dropped {
            repeated |= previous_c_generation == 2 && select_after_split;
        }
        if !initiator
            && dropped
            && previous_c_generation == 1
            && committed
            && row.frame.get(27..29) == Some(&[1, 4])
        {
            select_after_split = true;
        }
        let incoming =
            (dropped || !cut) && !row.frame.is_empty() && !is_type_control(&row.frame, case);
        dropped |= cut;
        if outgoing.is_some() || !row.frame.is_empty() {
            timeline.push((
                now,
                row.generation,
                committed,
                outgoing
                    .as_ref()
                    .and_then(|p| p.get(27..34))
                    .map(<[u8]>::to_vec),
                row.frame.get(27..34).map(<[u8]>::to_vec),
                leaf.capability_phase(),
            ));
        }
        if incoming {
            publish(ingress, live_link.get(), &row.frame, now, 77);
        }
        if !committed {
            let ready = root
                .maintain(
                    RoutedReauthVisit {
                        predecessor,
                        visit: |io: RoutedReauthIo<
                            '_,
                            'static,
                            'static,
                            'static,
                            Capture,
                            MixedCrypto,
                            Counters,
                            2,
                            2,
                            8,
                            2,
                            1,
                            1,
                            FRAME,
                            192,
                        >,
                                t| {
                            let mut signer = Signer;
                             leaf.retire_with_capability(io.adapter, io.driver, t)
                                .unwrap_or_else(|e| panic!("retire {case:?}, round2={fresh}, phase={:?}, t={t}: {e:?}", leaf.phase()));
                            if incoming {
                                let prior = (leaf.phase(), leaf.record());
                                match leaf.receive_with_capability(
                                    io.adapter,
                                    io.security,
                                    &mut signer,
                                    io.crypto,
                                    io.scratch,
                                    t,
                                ) {
                                    Ok(_) | Err(Error::Replay) => {}
                                    Err(Error::State)
                                        if prior.0 == PeerReauthPhase::Established
                                            && row.frame.get(27..29) == Some(&[0, 20]) =>
                                    {
                                        assert_eq!((leaf.phase(), leaf.record()), prior);
                                    }
                                    Err(e) => panic!(
                                        "Rust Reauth {:?}, opcode {:?}, t={t}: {e:?}",
                                        leaf.phase(),
                                        row.frame.get(27..29)
                                    ),
                                }
                            }
                            if leaf.phase() == PeerReauthPhase::AwaitDurability {
                                let end = parents
                                    .iter()
                                    .map(|h| {
                                        io.identity.binding_get(*h, t).unwrap().local_deadline_us()
                                    })
                                    .chain([io.identity.authority_view(t)?.deadline()])
                                    .min()
                                    .unwrap();
                                let r = leaf.record();
                                assert_eq!(r.next_session, if fresh { 3 } else { 2 });
                                if fresh {
                                    assert_eq!((r.previous_session, r.responder_history.session), (2, 2));
                                    assert_eq!((r.transaction, r.origin_generation, r.hop_generation), (102, 6, 4));
                                }
                                io.crypto.expected = r.candidate(initiator, 1, begin, end)?;
                                io.crypto.reauth = Some(r);
                                leaf.persist(
                                    io.adapter,
                                    io.security,
                                    io.crypto,
                                    &mut signer,
                                    store,
                                    t,
                                 ).unwrap_or_else(|e| panic!("persist {case:?}, init={initiator}, round2={fresh}, phase={:?}, t={t}, begin={begin}, record={:?}: {e:?}", leaf.phase(), leaf.record()));
                                assert!(!leaf.finish_durability(
                                    io.adapter,
                                    io.security,
                                    store,
                                    t
                                )?);
                                let acl = auth_acl(io.crypto.expected, service);
                                if !fresh && case.recover() && case.deny_rust() {
                                    repair_rules = Some(&*Box::leak(
                                        multi_acl(acl.clone(), io.crypto.expected, false)
                                            .into_boxed_slice(),
                                    ));
                                }
                                let acl = if case.multi() {
                                    multi_acl(acl, io.crypto.expected, !fresh && case.deny_rust())
                                } else {
                                    acl
                                };
                                let acl = Box::leak(acl.into_boxed_slice());
                                leaf.bind_pending_session_acl(io.security, acl)?;
                                drive_media(store, flash, t);
                                assert!(leaf.finish_durability(
                                    io.adapter,
                                    io.security,
                                    store,
                                    t
                                )?);
                                assert_eq!(flash.slots[2].witness, if fresh { 3 } else { 2 });
                            }
                            let mut c0 = Counter(1);
                            let mut hs = Hop(1);
                            let counters = if let Ok(p) = leaf.session(io.adapter, io.security, t) {
                                if !io.counters.0.iter().any(|r| r.0 == p.session) {
                                    io.counters
                                        .0
                                        .push((p.session, Counter(1), Hop(1), Origin(1)));
                                }
                                let v =
                                    io.counters.0.iter_mut().find(|r| r.0 == p.session).unwrap();
                                (&mut v.1, &mut v.2)
                            } else {
                                (&mut c0, &mut hs)
                            };
                            leaf.drive_with_capability(
                                io.adapter,
                                io.security,
                                &mut signer,
                                io.crypto,
                                counters.0,
                                counters.1,
                                io.driver,
                                io.scratch,
                                t,
                             ).unwrap_or_else(|e| panic!("drive {case:?}, init={initiator}, round2={fresh}, phase={:?}, t={t}: {e:?}", leaf.phase()));
                            Ok(leaf
                                .native_handoff_ready(io.adapter, io.security, t)
                                .is_ok())
                        },
                    },
                    now,
                )
                .unwrap_or_else(|e| panic!("visit {case:?}, init={initiator}, round2={fresh}, phase={:?}, t={now}: {e:?}", leaf.phase()));
            if ready && !(case.deny_rust() && rejected && !repaired) {
                if case == Case::All {
                    for c in &channels[..service_count] {
                        inbox.send(c.id, c.targets[0].unwrap(), b"hold").unwrap();
                    }
                }
                if case.recover() && case.deny_rust() && !rejected {
                    assert_eq!(
                        root.maintain(
                            RoutedReauthResolution::RepairDataAcl {
                                predecessor,
                                successor: &mut leaf,
                                rules: repair_rules.unwrap(),
                            },
                            now
                        ),
                        Err(Error::State)
                    );
                }
                let result = root.maintain(
                    RoutedReauthResolution::Adopt {
                        predecessor,
                        successor: &mut leaf,
                    },
                    now,
                );
                if case.deny_rust() && !repaired {
                    assert_eq!(
                        result,
                        Err(Error::Access),
                        "second Service must reject the whole batch"
                    );
                    assert_eq!(leaf.phase(), PeerReauthPhase::Established);
                    root.maintain(
                        RoutedReauthVisit {
                            predecessor,
                            visit: |io: RoutedReauthIo<
                                '_,
                                'static,
                                'static,
                                'static,
                                Capture,
                                MixedCrypto,
                                Counters,
                                2,
                                2,
                                8,
                                2,
                                1,
                                1,
                                FRAME,
                                192,
                            >,
                                    t| {
                                assert_eq!(io.endpoint_count, 2);
                                assert_eq!(io.previous.session, peer.session);
                                assert!(
                                    leaf.native_handoff_ready(io.adapter, io.security, t)
                                        .is_ok()
                                );
                                Ok(())
                            },
                        },
                        now,
                    )
                    .unwrap();
                    // Both original subscriptions/targets still belong to this Root, but
                    // neither Service can send under the privately prepared successor.
                    for (i, h) in subs.iter().enumerate() {
                        assert!(!inbox.subscription_quiescent(*h).unwrap());
                        inbox
                            .send(channels[i].id, channels[i].targets[0].unwrap(), b"hold")
                            .unwrap();
                    }
                    for t in now + 1..now + 8 {
                        root.step(t, 12).unwrap();
                        root.dispatch(t, 8).unwrap();
                    }
                    assert!(outbox.borrow().iter().all(|frame| !is_data(frame)));
                    assert!(delivery.iter().all(|handler| handler.1.borrow().len() == 1));
                    rejected = true;
                    if !case.recover() {
                        break;
                    }
                    now += 8;
                } else {
                    adopted = Some(result.unwrap_or_else(|e| panic!("adopt Rust at {now}: {e:?}")));
                    committed = true;
                }
            }
        }
        root.step(now, 12).unwrap();
        root.dispatch(now, 8).unwrap();
        saw_split |= dropped && committed != (row.generation == 2);
        previous_c_generation = row.generation;
        if case.recover() && rejected && committed != (row.generation == 2) && !repaired {
            assert!(row.delivered.iter().all(Vec::is_empty));
            assert!(delivery.iter().all(|handler| handler.1.borrow().len() == 1));
            assert_eq!(flash.slots[2].witness, 2);
            repair_after.get_or_insert(now + 100);
        }
        let c_final = if case.fresh() {
            if case.deny_c() { 2 } else { 3 }
        } else {
            2
        };
        if committed
            && row.generation == c_final
            && (!case.fresh() || fresh)
            && outbox.borrow().is_empty()
        {
            if fresh {
                assert_eq!(row.durable, [3, 3]);
                if case.reopen() {
                    let c_old = if initiator { 9 } else { 3 };
                    assert_eq!(row.link_generation, c_old + 1);
                }
            }
            break;
        }
    }
    if matches!(case, Case::DenyC | Case::DenyRust) {
        assert!(
            rejected,
            "missing expected rejection for {case:?}, initiator={initiator}"
        );
        return;
    }
    if case.fresh() {
        assert!(rejected && fresh && committed);
        assert_eq!(previous_c_generation, if case.deny_c() { 2 } else { 3 });
        assert_eq!(flash.slots[2].witness, 3);
        for wire in &expired_c1 {
            now += 10;
            if !case.deny_c() {
                publish(ingress, live_link.get(), wire, now, 77);
            }
            let row = tick(c, now, case.deny_c().then_some(wire.as_slice()), case);
            assert_eq!(row.durable, [3, 3]);
            assert!(row.delivered.iter().all(Vec::is_empty));
            root.step(now, 16).unwrap();
            root.dispatch(now, 8).unwrap();
            assert!(delivery.iter().all(|handler| handler.1.borrow().len() == 1));
        }
    } else if case.recover() {
        assert!(
            rejected
                && repaired
                && repair_after.is_some()
                && committed
                && previous_c_generation == 2,
            "missing split/recovery for {case:?}, initiator={initiator} @ {now}: C={previous_c_generation}, Rust={committed}, rejected={rejected}, repaired={repaired}, recent={:?}",
            &timeline[timeline.len().saturating_sub(12)..]
        );
        assert_eq!(flash.slots[2].witness, 2);
        if case == Case::RecoverRust {
            assert!(
                root.maintain(
                    RoutedReauthResolution::RepairDataAcl {
                        predecessor,
                        successor: &mut leaf,
                        rules: repair_rules.unwrap(),
                    },
                    now
                )
                .is_err()
            );
        }
    } else if case.typed() {
        assert!(committed && previous_c_generation == 2);
        assert_eq!(flash.slots[2].witness, 2);
    } else {
        assert!(
            committed && dropped && saw_split && repeated,
            "split ACK: initiator={initiator}, local={committed}, dropped={dropped}, split={saw_split}, retry-after-adopt={repeated}, phase={:?}/{:?}, recent={:?}",
            leaf.phase(),
            leaf.capability_phase(),
            &timeline[timeline.len().saturating_sub(28)..],
        );
    }
    // Both held C1 packets arrive for the first time, after their Session retired.
    for (i, handler) in delivery[..service_count].iter().enumerate() {
        now += 10;
        publish(ingress, live_link.get(), &old[1][i], now, 77);
        let row = tick(c, now, Some(&old[0][i]), case);
        assert_eq!(row.generations, [previous_c_generation; 2]);
        assert!(row.delivered.iter().all(Vec::is_empty));
        root.step(now, 16).unwrap();
        root.dispatch(now, 8).unwrap();
        assert_eq!(handler.1.borrow().len(), 1);
    }
    if case.typed() {
        // These confirmations were withheld before their first delivery,
        // not copies of confirmations already seen by the replay window.
        command(c, 'M', now, "UNMATCHED");
        assert_eq!(inbox.publish(publishers[0], &early), Err(Error::Access));
        now += 10;
        publish(ingress, live_link.get(), &late_control[1], now, 77);
        let row = tick(c, now, Some(&late_control[0]), case);
        assert_eq!(row.generations, [2, 2]);
        assert!(row.delivered.iter().all(Vec::is_empty));
        root.step(now, 16).unwrap();
        root.dispatch(now, 8).unwrap();
        assert_eq!(delivery[0].1.borrow().len(), 1);
        command(c, 'M', now, "UNMATCHED");
        assert_eq!(inbox.publish(publishers[0], &early), Err(Error::Access));
        // C protects the *old logical confirmation body* anew using its
        // current durable Session, so testing only the Hop/Origin tag is
        // insufficient: the type matcher must reject the old generation.
        let stale = type_test_packet(c, 'X', now);
        assert_eq!(type_control_kind(&stale, 1), 2);
        assert_eq!(&stale[13..69], &late_control[1][13..69]);
        assert_ne!(stale, late_control[1]);
        now += 10;
        publish(ingress, live_link.get(), &stale, now, 77);
        root.step(now, 16).unwrap();
        root.dispatch(now, 8).unwrap();
        assert_eq!(inbox.publish(publishers[0], &early), Err(Error::Access));
        let _ = exchange_type_control(c, &mut now, case, 2, false, outbox, |t, wire| {
            if !wire.is_empty() {
                publish(ingress, live_link.get(), wire, t, 77);
            }
            root.step(t, 16).unwrap();
            root.dispatch(t, 8).unwrap();
            assert_eq!(delivery[0].1.borrow().len(), 1);
        });
    }
    exchange(
        c,
        &mut root,
        &mut now,
        [
            if case.typed() {
                &[0x09, 0xee, 0x02, 0xa5]
            } else {
                b"new1"
            },
            b"new2",
        ],
        previous_c_generation,
    );
    if case.typed() {
        // Establishing a new match does not make predecessor business valid.
        now += 10;
        publish(ingress, live_link.get(), &old[1][0], now, 77);
        let row = tick(c, now, Some(&old[0][0]), case);
        assert_eq!(row.generations, [2, 2]);
        assert!(row.delivered.iter().all(Vec::is_empty));
        root.step(now, 16).unwrap();
        root.dispatch(now, 8).unwrap();
        assert_eq!(delivery[0].1.borrow().len(), 2);
    }
    for h in subs {
        inbox.close_subscription(h).unwrap();
        assert!(inbox.subscription_quiescent(h).unwrap());
    }
    root.stop().unwrap();
    for _ in 0..8 {
        if root.quiescent() {
            break;
        }
        now += 1;
        root.step(now, 8).unwrap();
    }
    assert!(root.quiescent());
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_msg_m6_current_match_and_original_handles_after_reauth() {
    for c_device in [true, false] {
        join_and_capability(c_device, 127, 160, Continuation::Native(Case::Typed));
    }
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_msg_m6_equal_size_different_fingerprint_stays_closed() {
    for c_device in [true, false] {
        join_and_capability(
            c_device,
            127,
            160,
            Continuation::Native(Case::TypedMismatch),
        );
    }
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_msg_m6_one_way_data_acl_still_matches() {
    join_and_capability(true, 127, 160, Continuation::Native(Case::TypedOneWay));
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_msg_m6_t32_despite_large_link_fails_closed() {
    join_and_capability(true, 160, 160, Continuation::Native(Case::TypedSmall));
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_original_native_handles_both_roles_and_lost_ack() {
    for c_device in [true, false] {
        for (d, a) in [(160, 160), (127, 160)] {
            join_and_capability(c_device, d, a, Continuation::Native(Case::Single));
        }
    }
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_same_session_two_services_switch_with_original_handles() {
    for c_device in [true, false] {
        for (d, a) in [(160, 160), (127, 160)] {
            join_and_capability(c_device, d, a, Continuation::Native(Case::All));
        }
    }
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_denied_second_service_cannot_partially_switch_either_endpoint() {
    for c_device in [true, false] {
        for case in [Case::DenyC, Case::DenyRust] {
            join_and_capability(c_device, 127, 160, Continuation::Native(case));
        }
    }
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_split_c_recovers_without_replacing_native_handles() {
    for c_device in [true, false] {
        join_and_capability(c_device, 127, 160, Continuation::Native(Case::RecoverC));
    }
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_split_rust_recovers_without_replacing_native_handles() {
    for c_device in [true, false] {
        join_and_capability(c_device, 127, 160, Continuation::Native(Case::RecoverRust));
    }
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_split_expired_rust_cannot_reopen_the_group() {
    join_and_capability(true, 127, 160, Continuation::Native(Case::ExpireRust));
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_expired_group_recovers_with_fresh_reauth() {
    for c_device in [true, false] {
        for case in [Case::FreshC, Case::FreshRust] {
            join_and_capability(c_device, 127, 160, Continuation::Native(case));
        }
    }
}

#[test]
#[ignore = "requires the independent C dynamic Native Host executable"]
fn mixed_reopened_link_recovers_original_group_on_new_generation() {
    for c_device in [true, false] {
        for case in [Case::ReopenC, Case::ReopenRust] {
            join_and_capability(c_device, 127, 160, Continuation::Native(case));
        }
    }
}
