//! Native facade exercises the actual routed Coordinator, not a fake Backend.
use super::*;
mod security {
    pub(super) type Crypto = super::ReauthCrypto;
}
#[path = "../../native_backend_support/test_cipher.rs"]
mod test_cipher;
use std::cell::{Cell, RefCell};
use std::collections::VecDeque;
use ucn_native::{
    Channel, CommandPort, Destination, Inbox, NativeRoot, QueuePolicy, Sample, SampleHandler,
    SecurityMinimum, Source,
};
#[path = "native/handoff.rs"]
mod handoff;
#[path = "native/mixed_match.rs"]
mod mixed_match;
#[path = "native/origin_handoff.rs"]
mod origin_handoff;

#[test]
fn native_routed_api_uses_current_endpoint_and_original_receive_metadata() {
    with_mesh_candidates(256, true, |a, _, _| {
        let (routed, endpoint) = data_node::root(a);
        let endpoint = endpoint.unwrap();
        a.adapter.try_set_rx_enabled(false).unwrap();
        let config = [RoutedNativeEndpoint {
            endpoint,
            principal_digest: 33,
        }];
        let resources = NativeRoutedResources {
            identity: &a.identity,
            security: &mut a.security,
            capabilities: &mut a.caps,
            adapter: &mut a.adapter,
            crypto: &mut a.crypto,
            counters: &mut a.counters,
            driver: &mut a.driver,
            scratch: &mut SecurityPacketWorkspace::<320>::new(),
        };
        let mut routed = routed;
        let backend = NativeRoutedBackend::new(&mut routed, resources, &config, 11, 20).unwrap();
        assert_eq!(
            ucn_native::Backend::principal(&backend, fixed_binding(2).address),
            Some(33)
        );
    });
}

#[test]
fn native_local_channel_must_fit_an_actual_outbound_endpoint_policy() {
    with_mesh_candidates(256, true, |a, _, _| {
        let mut routed = RoutedNode::<3, 12, 6, 2, 2, 256, 2, 4, 8, 2>::new(
            route_config(480),
            a.routes.config(),
            100,
            DatagramConfig {
                lifetime_us: 1500,
                max_hops: HopLimit::new(8).unwrap(),
                required_capability_bits: 0,
            },
            a.identity.callback_gate(),
        )
        .unwrap();
        let peer = a.peers[2].unwrap();
        let endpoint = routed
            .register_endpoint(
                peer.session,
                CurrentFacts {
                    now_us: 20,
                    ..peer.facts
                },
                peer.fingerprint,
                [a.bindings[0], a.bindings[2]],
                DatagramEndpointPolicy {
                    service: ServiceId::new(0x40).unwrap(),
                    traffic_ceiling: TrafficClass::Q3,
                    max_payload_bytes: 2,
                },
                &a.identity,
                &a.security,
                20,
            )
            .unwrap();
        a.adapter.try_set_rx_enabled(false).unwrap();
        let config = [RoutedNativeEndpoint {
            endpoint,
            principal_digest: 3,
        }];
        let mut scratch = SecurityPacketWorkspace::<320>::new();
        let io = NativeRoutedResources {
            identity: &a.identity,
            security: &mut a.security,
            capabilities: &mut a.caps,
            adapter: &mut a.adapter,
            crypto: &mut a.crypto,
            counters: &mut a.counters,
            driver: &mut a.driver,
            scratch: &mut scratch,
        };
        let mut backend = NativeRoutedBackend::new(&mut routed, io, &config, 1, 20).unwrap();
        let mut c = channel(0);
        c.sources = [None; 16];
        c.sources[0] = Some(Source {
            address: fixed_binding(0).address,
            binding: fixed_binding(0).generation,
            principal_digest: 1,
        });
        c.targets = [None; 8];
        let inbox = Box::leak(Box::new(Inbox::<4>::new()));
        assert_eq!(
            ucn_native::Backend::install(&mut backend, &[c], inbox),
            Err(Error::Policy)
        );
        ucn_native::Backend::start(&mut backend, 21).unwrap();
        assert!(
            ucn_native::Backend::validate(
                &backend,
                ucn_native::BackendScope::LOCAL,
                c.sources[0].unwrap(),
                &c,
                22
            )
            .is_err()
        );
        c.traffic_class = TrafficClass::Q3;
        c.payload_bytes = 2;
        assert_eq!(
            ucn_native::Backend::validate(
                &backend,
                ucn_native::BackendScope::LOCAL,
                c.sources[0].unwrap(),
                &c,
                22
            ),
            Ok([0; 16])
        );
    });
}

fn permanent_nodes(encrypted: bool) -> [&'static mut Node<'static>; 3] {
    permanent_nodes_mtu(encrypted, 256)
}
fn permanent_nodes_mtu(encrypted: bool, mtu: usize) -> [&'static mut Node<'static>; 3] {
    let [a, b, c] = core::array::from_fn(|id| {
        let mut result = None;
        with_store(|p, m| result = Some(permanent_node_mtu(id, encrypted, mtu, p, m)));
        result.unwrap()
    });
    admit_mesh(a, b, c);
    [a, b, c]
}
fn permanent_node(
    id: usize,
    encrypted: bool,
    store: &mut Store<'_>,
    media: &mut MeshMedia,
) -> &'static mut Node<'static> {
    permanent_node_mtu(id, encrypted, 256, store, media)
}
fn permanent_node_mtu(
    id: usize,
    encrypted: bool,
    mtu: usize,
    store: &mut Store<'_>,
    media: &mut MeshMedia,
) -> &'static mut Node<'static> {
    permanent_node_origin(id, encrypted, mtu, store, media, 1)
}
fn permanent_node_origin(
    id: usize,
    encrypted: bool,
    mtu: usize,
    store: &mut Store<'_>,
    media: &mut MeshMedia,
    generation: u32,
) -> &'static mut Node<'static> {
    permanent_node_origin_fixture(id, encrypted, mtu, store, media, generation, false)
}
fn permanent_node_origin_fixture(
    id: usize,
    encrypted: bool,
    mtu: usize,
    store: &mut Store<'_>,
    media: &mut MeshMedia,
    generation: u32,
    origin_reauth: bool,
) -> &'static mut Node<'static> {
    let gate = Box::leak(Box::new(
        CallbackGate::new(101 + u32::try_from(id).unwrap()).unwrap(),
    ));
    let ingress = Box::leak(Box::new(
        MeshIngress::new(201 + u32::try_from(id).unwrap()).unwrap(),
    ));
    let domains = Box::leak(Box::new([DOMAINS[1], DOMAINS[2], DOMAINS[3]]));
    let mut cs = candidates(id);
    let mut successor = None;
    if id != 1 {
        let mut end = c1_path::endpoint_candidate(id, 2 - id);
        if origin_reauth {
            end.transcript_digest = [0x55; 32];
        }
        if encrypted {
            end.origin_level = SecurityLevel::Confidential;
            end.origin_tx.suite = SuiteId::OriginAes128Gcm;
            end.origin_rx.suite = SuiteId::OriginAes128Gcm;
        }
        cs.push(end);
        if generation != 1 {
            end.session_generation = PeerSessionGeneration::new(generation).unwrap();
            end.origin_tx.key_generation = generation;
            end.origin_rx.key_generation = generation;
            end.origin_fingerprint = Fingerprint::new([24; 16]).unwrap();
            end.hop_fingerprint = Fingerprint::new([25; 16]).unwrap();
            end.transcript_digest = [26; 32];
            successor = Some(end);
        }
    }
    let ds = Box::leak(rules(&cs).into_boxed_slice());
    let mut acl = acl(&cs);
    if let Some(next) = successor {
        let aliases: Vec<_> = acl
            .iter()
            .filter(|r| r.context_fingerprint == Fingerprint::new([20; 16]).unwrap())
            .map(|r| AclRule {
                context_fingerprint: next.origin_fingerprint,
                ..*r
            })
            .collect();
        acl.extend(aliases);
    }
    let control_acl: Vec<_> = acl
        .iter()
        .filter(|r| r.protocol_opcode == 0)
        .map(|r| AclRule {
            service: ServiceId::new(0x41).unwrap(),
            ..*r
        })
        .collect();
    acl.extend(control_acl);
    if origin_reauth {
        for hop in cs.iter().filter(|c| c.hop_profile == HopProfile::H1) {
            for protocol_opcode in 0x17..=0x1a {
                for direction in [AccessDirection::Inbound, AccessDirection::Outbound] {
                    acl.push(AclRule {
                        peer_principal: hop.peer.principal,
                        peer_binding_generation: hop.peer.generation,
                        context_fingerprint: hop.hop_fingerprint,
                        service: ServiceId::new(0x43).unwrap(),
                        protocol_opcode,
                        direction,
                    });
                }
            }
        }
    }
    let acl = Box::leak(acl.into_boxed_slice());
    let mut n = node(id, mtu, gate, ingress, domains, &cs, ds, acl, store, media);
    if let Some(next) = successor {
        let old = n.peers[2 - id].unwrap();
        n.security.fence(old.session).unwrap();
        n.security.retire_fenced(old.session).unwrap();
        let domain = ds.last().unwrap().domain;
        let session = activate_at(&mut n.security, store, media, next, domain, 14);
        n.counters
            .0
            .push((session, Counter(1), Hop(1), OriginCounter(1)));
        n.peers[2 - id] = Some(JournalPeer {
            session,
            fingerprint: next.origin_fingerprint,
            ..old
        });
    }
    Box::leak(Box::new(n))
}

#[cfg(feature = "peer-reauth")]
fn rust_cold_fixture(now: u64) -> &'static mut Node<'static> {
    let gate = Box::leak(Box::new(CallbackGate::new(902).unwrap()));
    let ingress = Box::leak(Box::new(MeshIngress::new(903).unwrap()));
    let domains = Box::leak(Box::new([DOMAINS[1], DOMAINS[2], DOMAINS[3]]));
    // Fresh Authority/Binding leases are a prerequisite from the product
    // trust service, not part of Origin crash recovery. The Host provisions
    // the current parents separately; no previous in-memory Owner is reused.
    let mut identity = None;
    with_store(|p, m| identity = Some(bindings(gate, domains, p, m)));
    let (identity, bindings) = identity.unwrap();
    let hop = candidates(2)[0];
    let origin_rule = c1_path::endpoint_candidate(2, 0);
    let cs = [hop, origin_rule];
    let ds = Box::leak(rules(&cs).into_boxed_slice());
    let security = security_mesh(gate, ds, &[]);
    let mut adapter = MeshAdapter::new(903, ingress).unwrap();
    let link = adapter.open_link(1, 18, 127).unwrap();
    adapter.try_set_rx_enabled(true).unwrap();
    let caps = CapabilityOwner::new(CapabilityConfig {
        runtime_instance: 1,
        security_owner_instance: 8,
        realm: RealmId::new(1).unwrap(),
        local_record: super::super::capability_join::record(18, 127),
        capability_lease_us: 2500,
        discovery_lease_us: 2500,
    })
    .unwrap();
    let node = Node {
        id: 2,
        identity,
        bindings,
        security,
        caps,
        peers: [None; 3],
        adapter,
        ingress,
        link,
        root: RouteRuntime::new(route_config(252), gate).unwrap(),
        routes: RouteOwner::new(route_owner(hop.local, 272).config(), now).unwrap(),
        crypto: ReauthCrypto {
            expected: hop,
            record: None,
        },
        counters: Counters(Vec::new()),
        driver: Driver::new(DriverSubmit::Complete(TerminalOutcome::Success)),
    };
    Box::leak(Box::new(node))
}
fn admit_mesh(a: &mut Node<'_>, b: &mut Node<'_>, c: &mut Node<'_>) {
    advertise(a, b);
    advertise(b, a);
    advertise(b, c);
    advertise(c, b);
}

struct MediaDriver {
    sent: &'static Outbox,
    backpressure: &'static Cell<usize>,
    reply_probe: Option<&'static ReplyProbe>,
}
struct ReplyProbe {
    armed: Cell<bool>,
    token: Cell<Option<TxToken>>,
    unknown_cancel: bool,
    hold_origin_control: bool,
}
type Outbox = RefCell<Vec<(u32, Vec<u8>)>>;
type MeshRouted = RoutedNode<'static, 3, 12, 6, 2, 2, 256, 2, 4, 8, 2>;
type NativeMeshBackend = NativeRoutedBackend<
    'static,
    'static,
    'static,
    MediaDriver,
    test_cipher::TestCrypto,
    Counters,
    3,
    12,
    6,
    2,
    2,
    256,
    2,
    4,
    8,
    2,
    3,
    4,
    8,
    3,
    2,
    1,
    1,
    320,
>;
type NativeFixture = (
    NativeRoot<4, NativeMeshBackend>,
    &'static Received,
    &'static Outbox,
    Option<&'static Received>,
);
impl TxDriver for MediaDriver {
    fn submit(&mut self, _: LinkHandle, _: &[u8], _: TxToken) -> DriverSubmit {
        panic!("routed TX must select a precise neighbour locator")
    }
    fn cancel(&mut self, token: TxToken) -> DriverCancel {
        match self.reply_probe.filter(|p| p.token.get() == Some(token)) {
            Some(p) if p.unknown_cancel => DriverCancel::Unknown,
            Some(_) => DriverCancel::NotCancelled,
            None => DriverCancel::Cancelled,
        }
    }
}
impl PeerTxDriver for MediaDriver {
    fn submit_peer(
        &mut self,
        _: LinkHandle,
        to: u32,
        frame: &[u8],
        token: TxToken,
    ) -> DriverSubmit {
        assert!((100..103).contains(&to));
        if frame[0] & 15 == 1 && self.backpressure.get() > 0 {
            self.backpressure.set(self.backpressure.get() - 1);
            return DriverSubmit::NotSubmitted;
        }
        self.sent.borrow_mut().push((to, frame.to_vec()));
        if let Some(probe) = self.reply_probe {
            let selected = if probe.hold_origin_control {
                frame.len() == 101 && frame[0] == 0x61
            } else {
                frame.get(27..29) == Some(&[1, 5])
            };
            if selected && probe.armed.replace(false) {
                assert!(probe.token.replace(Some(token)).is_none());
                return DriverSubmit::Submitted;
            }
        }
        DriverSubmit::Complete(TerminalOutcome::Success)
    }
}
struct Received(RefCell<Vec<Sample>>);
impl SampleHandler for Received {
    fn receive(&self, s: &Sample, _: &dyn CommandPort) {
        if !s.local {
            self.0.borrow_mut().push(*s);
        }
    }
}
fn channel(id: usize) -> Channel {
    let mut c = Channel {
        id: 1,
        service: ServiceId::new(0x40).unwrap(),
        schema_id: 1,
        schema_revision: 1,
        payload_bytes: 3,
        traffic_class: TrafficClass::Q2,
        queue: QueuePolicy::KeepLatest,
        security: SecurityMinimum::OriginAuth,
        max_local_age_us: 10000,
        sources: [None; 16],
        targets: [None; 8],
    };
    for n in 0..3 {
        let b = fixed_binding(n);
        c.sources[n] = Some(Source {
            address: b.address,
            binding: b.generation,
            principal_digest: u64::try_from(n + 1).unwrap(),
        });
    }
    for (i, n) in (0..3).filter(|n| *n != id).enumerate() {
        let b = fixed_binding(n);
        c.targets[i] = Some(Destination {
            address: b.address,
            binding: b.generation,
        });
    }
    c
}
fn native_root(node: &'static mut Node<'static>, delayed: bool) -> NativeFixture {
    native_root_with_neighbors(node, delayed, 2).0
}
fn native_root_with_neighbors(
    node: &'static mut Node<'static>,
    delayed: bool,
    backpressure: usize,
) -> (
    NativeFixture,
    [Option<RoutePeerHandle>; 3],
    ucn_native::Handle,
) {
    native_root_with_reply_probe(node, delayed, backpressure, None)
}
fn native_root_with_reply_probe(
    node: &'static mut Node<'static>,
    delayed: bool,
    backpressure: usize,
    reply_probe: Option<&'static ReplyProbe>,
) -> (
    NativeFixture,
    [Option<RoutePeerHandle>; 3],
    ucn_native::Handle,
) {
    native_root_with_peer_filter(node, delayed, backpressure, reply_probe, None)
}
fn native_root_with_peer_filter(
    node: &'static mut Node<'static>,
    delayed: bool,
    backpressure: usize,
    reply_probe: Option<&'static ReplyProbe>,
    only: Option<usize>,
) -> (
    NativeFixture,
    [Option<RoutePeerHandle>; 3],
    ucn_native::Handle,
) {
    native_root_fixture(node, delayed, backpressure, reply_probe, only, None)
}

fn native_root_fixture(
    node: &'static mut Node<'static>,
    delayed: bool,
    backpressure: usize,
    reply_probe: Option<&'static ReplyProbe>,
    only: Option<usize>,
    typed: Option<([u8; 32], u16)>,
) -> (
    NativeFixture,
    [Option<RoutePeerHandle>; 3],
    ucn_native::Handle,
) {
    native_root_fixture_with(
        node,
        delayed,
        backpressure,
        reply_probe,
        only,
        typed,
        |_| {},
        None,
    )
}

#[allow(
    clippy::too_many_arguments,
    reason = "local project fixture controls the real adapters"
)]
fn native_root_fixture_with(
    node: &'static mut Node<'static>,
    delayed: bool,
    backpressure: usize,
    reply_probe: Option<&'static ReplyProbe>,
    only: Option<usize>,
    typed: Option<([u8; 32], u16)>,
    configure: impl FnOnce(&mut MeshRouted),
    origin_proof: Option<&'static test_cipher::FixtureOriginProof>,
) -> (
    NativeFixture,
    [Option<RoutePeerHandle>; 3],
    ucn_native::Handle,
) {
    let start = if typed.is_some_and(|(_, bytes)| bytes == 4) {
        1500
    } else {
        30
    };
    native_root_fixture_with_at(
        node,
        delayed,
        backpressure,
        reply_probe,
        only,
        typed,
        configure,
        origin_proof,
        None,
        20,
        start,
    )
}

#[allow(
    clippy::too_many_arguments,
    reason = "time and port are explicit test inputs"
)]
fn native_root_fixture_with_at(
    node: &'static mut Node<'static>,
    delayed: bool,
    backpressure: usize,
    reply_probe: Option<&'static ReplyProbe>,
    only: Option<usize>,
    typed: Option<([u8; 32], u16)>,
    configure: impl FnOnce(&mut MeshRouted),
    origin_proof: Option<&'static test_cipher::FixtureOriginProof>,
    maintenance: Option<MeshRouted>,
    setup_at: u64,
    start_at: u64,
) -> (
    NativeFixture,
    [Option<RoutePeerHandle>; 3],
    ucn_native::Handle,
) {
    // Every Peer has one Origin Endpoint for this Service. Direct peers reuse
    // the actual H1 Session; AC uses a different end-to-end H0 Session.
    let mut handles = Vec::new();
    let mut neighbors = [None; 3];
    let maintains_hop = maintenance.is_some();
    let mut routed = maintenance.unwrap_or_else(|| {
        let mut new = MeshRouted::new(
            route_config(180 + u32::try_from(node.id).unwrap()),
            node.routes.config(),
            100,
            DatagramConfig {
                lifetime_us: 1500,
                max_hops: HopLimit::new(8).unwrap(),
                required_capability_bits: 0,
            },
            node.identity.callback_gate(),
        )
        .unwrap();
        configure(&mut new);
        new
    });
    for (remote, neighbor) in neighbors.iter_mut().enumerate() {
        if typed.is_none() && only.is_some_and(|expected| remote != expected) {
            continue;
        }
        if remote.abs_diff(node.id) == 1 && !maintains_hop {
            let (peer, cap) = peer_reference(node, remote, setup_at);
            *neighbor = Some(
                routed
                    .register_neighbor(
                        peer,
                        [node.bindings[node.id], node.bindings[remote]],
                        &node.identity,
                        &node.security,
                        &node.caps,
                        cap,
                        &node.adapter,
                        1,
                        100 + u32::try_from(remote).unwrap(),
                        setup_at,
                    )
                    .unwrap(),
            );
        }
        if remote != node.id && (typed.is_none() || only == Some(remote)) {
            let peer = node.peers[remote].unwrap();
            let h = routed
                .register_endpoint(
                    peer.session,
                    CurrentFacts {
                        now_us: setup_at,
                        ..peer.facts
                    },
                    peer.fingerprint,
                    [node.bindings[node.id], node.bindings[remote]],
                    DatagramEndpointPolicy {
                        service: ServiceId::new(0x40).unwrap(),
                        traffic_ceiling: TrafficClass::Q1,
                        max_payload_bytes: 64,
                    },
                    &node.identity,
                    &node.security,
                    setup_at,
                )
                .unwrap();
            handles.push(RoutedNativeEndpoint {
                endpoint: h,
                principal_digest: u64::try_from(remote + 1).unwrap(),
            });
            if typed.is_some() {
                let endpoint = routed
                    .register_endpoint(
                        peer.session,
                        CurrentFacts {
                            now_us: setup_at,
                            ..peer.facts
                        },
                        peer.fingerprint,
                        [node.bindings[node.id], node.bindings[remote]],
                        DatagramEndpointPolicy {
                            service: ServiceId::new(0x41).unwrap(),
                            traffic_ceiling: TrafficClass::Q2,
                            max_payload_bytes: 64,
                        },
                        &node.identity,
                        &node.security,
                        setup_at,
                    )
                    .unwrap();
                handles.push(RoutedNativeEndpoint {
                    endpoint,
                    principal_digest: u64::try_from(remote + 1).unwrap(),
                });
            }
        }
    }
    node.adapter.try_set_rx_enabled(false).unwrap();
    let sent = Box::leak(Box::new(RefCell::new(Vec::new())));
    let driver = Box::leak(Box::new(MediaDriver {
        sent,
        backpressure: Box::leak(Box::new(Cell::new(backpressure))),
        reply_probe,
    }));
    let id = node.id;
    let crypto = test_cipher::TestCrypto::new(initial(
        fixed_binding(id),
        fixed_binding((id + 1) % 3),
        id < (id + 1) % 3,
    ))
    .with_origin_reauth_proof(origin_proof);
    let crypto = if typed.is_some_and(|(_, bytes)| bytes == 4) {
        crypto.with_c_fixture_tag()
    } else {
        crypto
    };
    let resources = NativeRoutedResources {
        identity: &node.identity,
        security: &mut node.security,
        capabilities: &mut node.caps,
        adapter: &mut node.adapter,
        crypto: Box::leak(Box::new(crypto)),
        counters: &mut node.counters,
        driver,
        scratch: Box::leak(Box::new(SecurityPacketWorkspace::<320>::new())),
    };
    let (data, control) = if typed.is_some() {
        (Some(handles[0].endpoint), Some(handles[1].endpoint))
    } else {
        (None, None)
    };
    let backend = NativeRoutedBackend::new(
        Box::leak(Box::new(routed)),
        resources,
        Box::leak(handles.into_boxed_slice()),
        u64::try_from(id + 1).unwrap(),
        setup_at,
    )
    .unwrap();
    let backend = if let Some((fingerprint, payload_bytes)) = typed {
        backend
            .with_type_match(Box::leak(Box::new([ucn_runtime::TypeMatchStorage::new(
                ucn_runtime::TypeMatchConfig {
                    data: data.unwrap(),
                    control: control.unwrap(),
                    descriptor: ucn_runtime::TypeDescriptor {
                        schema_id: 1,
                        revision: 1,
                        payload_bytes,
                        fingerprint,
                    },
                    transmit: true,
                    receive: true,
                    transaction_id: 123,
                    attempts: 8,
                    retry_us: 100,
                    timeout_us: 1400,
                },
            )])))
            .expect("independent current Origin context is eligible without a direct neighbour")
    } else {
        backend
    };
    #[cfg(feature = "peer-reauth")]
    let backend = backend
        .with_native_retry(Box::leak(Box::new(ucn_runtime::NativeRetryStorage::new())))
        .unwrap();
    let backend = Box::leak(Box::new(backend));
    let inbox = Box::leak(Box::new(Inbox::<4>::new()));
    let mut channel = channel(id);
    if let Some((_, bytes)) = typed {
        channel.payload_bytes = bytes;
    }
    if let Some(other) = only {
        let binding = fixed_binding(other);
        channel.targets = [None; 8];
        channel.targets[0] = Some(Destination {
            address: binding.address,
            binding: binding.generation,
        });
        channel.sources[3 - id - other] = None;
    }
    let mut root =
        NativeRoot::new_typed(backend, inbox, 700 + u32::try_from(id).unwrap(), &[channel])
            .unwrap();
    root.enable_lifecycle(Box::leak(Box::new(ucn_native::LifecycleStorage::new())))
        .unwrap();
    let receiver = Box::leak(Box::new(Received(RefCell::new(Vec::new()))));
    let subscription = inbox.subscribe(1, receiver).unwrap();
    let retained: Option<&'static Received> = if delayed {
        let next = Box::leak(Box::new(Received(RefCell::new(Vec::new()))));
        inbox.subscribe(1, next).unwrap();
        Some(next)
    } else {
        None
    };
    root.start(start_at).unwrap();
    ((root, receiver, sent, retained), neighbors, subscription)
}

#[test]
fn native_m6_matches_independent_origin_over_opaque_two_hop_path() {
    let [a, b, c] = permanent_nodes(false);
    let links = [
        (a.ingress, a.link),
        (b.ingress, b.link),
        (c.ingress, c.link),
    ];
    let ((mut a, ar, at, _), _, _) =
        native_root_fixture(a, false, 0, None, Some(2), Some(([0x19; 32], 3)));
    let (mut b, br, bt, _) = native_root(b, false);
    let ((mut c, cr, ct, _), _, _) =
        native_root_fixture(c, false, 0, None, Some(0), Some(([0x19; 32], 3)));
    let pa = a.commands().publisher(1).unwrap();
    let pc = c.commands().publisher(1).unwrap();
    assert_eq!(a.commands().publish(pa, b"abc"), Err(Error::Access));
    let mut pending = VecDeque::new();
    let mut sent = [false; 2];
    let mut control = [0; 3];
    for now in 31..1400 {
        for (id, (root, out)) in [(&mut a, at), (&mut b, bt), (&mut c, ct)]
            .into_iter()
            .enumerate()
        {
            root.step(now, 48).unwrap();
            root.dispatch(now, 8).unwrap();
            for (to, frame) in core::mem::take(&mut *out.borrow_mut()) {
                let to = usize::try_from(to - 100).unwrap();
                assert_eq!(id.abs_diff(to), 1);
                if frame[0] == 0x61 {
                    assert!(matches!(frame.len(), 48 | 101));
                    control[id] += usize::from(frame.len() == 101);
                }
                pending.push_back((id, to, frame));
            }
        }
        for _ in 0..pending.len() {
            let (from, to, frame) = pending.pop_front().unwrap();
            match links[to].0.rx_publish(
                links[to].1,
                &frame,
                RxMeta {
                    timestamp_us: now,
                    sender_discriminator: 100 + u32::try_from(from).unwrap(),
                },
            ) {
                Ok(_) => (),
                Err(Error::NoSpace) => pending.push_back((from, to, frame)),
                other => panic!("unexpected carrier RX {other:?}"),
            }
        }
        if !sent[0] {
            sent[0] = a.commands().publish(pa, b"abc").is_ok();
        }
        if !sent[1] {
            sent[1] = c.commands().publish(pc, b"cba").is_ok();
        }
        if !ar.0.borrow().is_empty() && !cr.0.borrow().is_empty() {
            break;
        }
    }
    assert!(sent.into_iter().all(|v| v));
    assert_eq!(&ar.0.borrow()[0].payload[..3], b"cba");
    assert_eq!(&cr.0.borrow()[0].payload[..3], b"abc");
    assert!(br.0.borrow().is_empty());
    assert!(control.into_iter().all(|n| n >= 2), "{control:?}");
}

#[test]
fn native_routed_fence_retires_exact_target_and_rejects_foreign_handle() {
    use ucn_runtime::RoutedPeerControl::{Drained, Fence};
    let [a, b, _] = permanent_nodes(false);
    let ((mut root, _, _, _), neighbors, _) = native_root_with_neighbors(a, false, 0);
    let (_, foreign, _) = native_root_with_neighbors(b, false, 0);
    let p = root.commands().publisher(1).unwrap();
    root.commands().publish(p, b"pre").unwrap();
    assert!(root.maintain(Fence(foreign[0].unwrap()), 31).is_err());
    root.maintain(Fence(neighbors[1].unwrap()), 31).unwrap();
    assert!(root.maintain(Drained(neighbors[1].unwrap()), 31).unwrap());
    assert!(!root.quiescent());
    root.step(32, 8).unwrap();
    root.commands().publish(p, b"new").unwrap();
}

#[test]
fn actual_native_fanout_multiple_origins_and_multihop_never_relabels_the_relay() {
    run_native(false, false);
}
#[test]
fn actual_native_o2_multihop_preserves_ciphertext_with_a_test_provider() {
    run_native(true, false);
}
#[test]
fn queued_native_multihop_sample_is_rejected_after_actual_identity_parent_expiry() {
    run_native(false, true);
}
fn run_native(encrypted: bool, delayed: bool) {
    let nodes = permanent_nodes(encrypted);
    let ingresses = nodes.each_ref().map(|n| (n.ingress, n.link));
    let [
        (mut a, ah, at, aprobe),
        (mut b, bh, bt, bprobe),
        (mut c, ch, ct, cprobe),
    ] = nodes.map(|node| native_root(node, delayed));
    let pa = a.commands().publisher(1).unwrap();
    let pc = c.commands().publisher(1).unwrap();
    a.commands().publish(pa, b"abc").unwrap();
    c.commands().publish(pc, b"cba").unwrap();
    let mut pending = VecDeque::new();
    let mut packets = Vec::new();
    for now in 31..1200 {
        for (i, (root, out)) in [(&mut a, at), (&mut b, bt), (&mut c, ct)]
            .into_iter()
            .enumerate()
        {
            root.step(now, 48).unwrap();
            for (to, packet) in core::mem::take(&mut *out.borrow_mut()) {
                let to = usize::try_from(to - 100).unwrap();
                packets.push((i, to, packet.clone()));
                pending.push_back((i, to, packet));
            }
        }
        for _ in 0..pending.len() {
            let (from, to, packet) = pending.pop_front().unwrap();
            match ingresses[to].0.rx_publish(
                ingresses[to].1,
                &packet,
                RxMeta {
                    timestamp_us: now,
                    sender_discriminator: 100 + u32::try_from(from).unwrap(),
                },
            ) {
                Ok(_) => {}
                Err(Error::NoSpace) => pending.push_back((from, to, packet)),
                other => panic!("unexpected carrier RX {other:?}"),
            }
        }
        if !delayed {
            a.dispatch(now, 8).unwrap();
            b.dispatch(now, 8).unwrap();
            c.dispatch(now, 8).unwrap();
        } else if ch.0.borrow().is_empty() {
            // Deliver the exact authenticated event to its first subscriber,
            // keeping the second recipient pending across parent expiry.
            c.dispatch(now, 1).unwrap();
        }
        if delayed && ch.0.borrow().len() == 1 {
            break;
        }
        if ah.0.borrow().len() == 1 && bh.0.borrow().len() == 2 && ch.0.borrow().len() == 1 {
            break;
        }
    }
    if delayed {
        assert!(
            packets
                .iter()
                .any(|(from, to, p)| *from == 1 && *to == 2 && p[0] == 0x61)
        );
        // Local age10000 and Session expiry remain valid; the actual Identity
        // Binding lease has expired. This must not be a facade-age false positive.
        for root in [&a, &b, &c] {
            assert_eq!(root.dispatch(4000, 8).unwrap(), 0);
        }
        assert!(ah.0.borrow().is_empty() && bh.0.borrow().is_empty());
        assert_eq!(ch.0.borrow().len(), 1);
        assert_eq!(ch.0.borrow()[0].principal, Some(fixed_binding(0).principal));
        for receiver in [aprobe, bprobe, cprobe].into_iter().flatten() {
            assert!(receiver.0.borrow().is_empty());
        }
        for root in [&mut a, &mut b, &mut c] {
            root.stop().unwrap();
            root.step(4001, 64).unwrap();
            assert!(root.quiescent());
        }
        return;
    }
    assert_eq!(
        (
            ah.0.borrow().len(),
            bh.0.borrow().len(),
            ch.0.borrow().len()
        ),
        (1, 2, 1)
    );
    for (destination, handler, expected) in
        [(0, ah, vec![2]), (1, bh, vec![0, 2]), (2, ch, vec![0])]
    {
        let mut origins = handler
            .0
            .borrow()
            .iter()
            .map(|s| {
                let n = usize::try_from(s.source.address.get() - 7).unwrap();
                assert_eq!(s.principal, Some(fixed_binding(n).principal));
                assert_eq!(s.origin_sequence, 1);
                assert_eq!(
                    s.protection,
                    Some(if encrypted && destination != 1 {
                        SecurityMinimum::Encrypted
                    } else {
                        SecurityMinimum::OriginAuth
                    })
                );
                assert_eq!(&s.payload[..3], if n == 0 { b"abc" } else { b"cba" });
                n
            })
            .collect::<Vec<_>>();
        origins.sort_unstable();
        assert_eq!(origins, expected);
    }
    let ac = packets
        .iter()
        .find(|(from, _, p)| *from == 0 && p[0] == 0x61 && p[5..7] == [0, 9])
        .unwrap();
    let bc = packets
        .iter()
        .find(|(from, to, p)| *from == 1 && *to == 2 && p[0] == 0x61 && p[3..5] == [0, 7])
        .unwrap();
    assert_eq!(&ac.2[3..ac.2.len() - 16], &bc.2[3..bc.2.len() - 16]);
    assert_eq!(ac.2[2], bc.2[2] + 1);
    assert_eq!(ac.2.len(), 13 + 3 + 16 + 16);
    for root in [&mut a, &mut b, &mut c] {
        root.stop().unwrap();
        root.step(1300, 64).unwrap();
        assert!(root.quiescent());
    }
}
