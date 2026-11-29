//! C and Rust start with separate, empty device Binding/Session records.
//! Only the product trust fixture and virtual cable are shared.
use super::*;
use BootstrapEvent as Ev;
use BootstrapPhase as Phase;

#[path = "mixed_join/trust.rs"]
mod trust;
use trust::*;
#[path = "mixed_join/business.rs"]
mod business;
use business::bidirectional;
#[cfg(all(feature = "peer-reauth", feature = "native-routed"))]
#[path = "mixed_join/native.rs"]
mod native_test;
#[cfg(feature = "peer-reauth")]
#[path = "mixed_join/reauth.rs"]
mod reauth_test;
#[cfg(feature = "peer-reauth")]
pub(super) use reauth_test::reauth_bundle;

fn join_step(c: &mut CPeer, now: u64, outgoing: Option<&[u8]>) -> (bool, Vec<u8>) {
    c.send(now, outgoing);
    let row = c.line();
    let f: Vec<_> = row.split_whitespace().collect();
    assert_eq!(f.len(), 6, "{row}");
    assert_eq!(
        f[..3],
        ["JOINSTEP", "0", "0"],
        "t={now} in={:?} {row}",
        outgoing.map(|p| &p[27..29])
    );
    (f[4] == "1", decode_carrier_hex(f[5]))
}

fn auth_acl(candidate: HandshakeCandidate, service: ServiceId) -> Vec<AclRule> {
    (0x101..=0x108)
        .chain([0, 0x201, 0x202, 0x203, 0x206])
        .flat_map(|op| {
            [candidate.origin_fingerprint, candidate.hop_fingerprint]
                .into_iter()
                .flat_map(move |fp| {
                    [AccessDirection::Inbound, AccessDirection::Outbound].map(move |direction| {
                        AclRule {
                            peer_principal: candidate.peer.principal,
                            peer_binding_generation: candidate.peer.generation,
                            context_fingerprint: fp,
                            service,
                            protocol_opcode: op,
                            direction,
                        }
                    })
                })
        })
        .collect()
}

#[derive(Clone, Copy)]
enum Continuation {
    JoinOnly,
    #[cfg(feature = "peer-reauth")]
    Successor {
        cut_response: bool,
    },
    #[cfg(all(feature = "peer-reauth", feature = "native-routed"))]
    Native(native_test::Case),
}

#[allow(clippy::too_many_lines)]
fn join_and_capability(
    c_device: bool,
    device_mtu: u16,
    authority_mtu: u16,
    continuation: Continuation,
) {
    #[cfg(all(feature = "peer-reauth", feature = "native-routed"))]
    let native = match continuation {
        Continuation::Native(case) => Some(case),
        _ => None,
    };
    #[cfg(not(all(feature = "peer-reauth", feature = "native-routed")))]
    let mode = "mixed-join";
    #[cfg(all(feature = "peer-reauth", feature = "native-routed"))]
    let mode = native.map_or("mixed-join", native_test::Case::mode);
    let mut c = CPeer::spawn_mode(mode, c_device, device_mtu, authority_mtu, false);
    let opening = c.line();
    let begin = opening
        .strip_prefix("JOIN ")
        .expect("no Session is shared")
        .trim()
        .parse::<u64>()
        .unwrap();
    let rust_device = !c_device;
    let mtu = if rust_device {
        device_mtu
    } else {
        authority_mtu
    };
    let generation = if rust_device { 3 } else { 9 };
    let gate = &*Box::leak(Box::new(CallbackGate::new(45).unwrap()));
    let policy = LeasePolicy {
        local_timer_max_slow_ppm: 0,
        local_timer_resolution_us: 1,
        local_timer_read_uncertainty_us: 0,
        timer_read_uncertainty_known: true,
        local_policy_max_lease_us: 8_000_000,
    };
    media(|store, flash| {
        assert_eq!(store.domain_get(BIND).unwrap().record_generation, 0);
        assert_eq!(store.domain_get(SESSION).unwrap().record_generation, 0);
        let domains = Box::leak(Box::new([BIND, BIND_REMOTE]));
        let mut identity = IdentityOwner::<2>::new(IdentityConfig {
            runtime_instance: 1,
            owner_instance: 5,
            persistence_business_owner_instance: 21,
            persistence_owner_instance: 3,
            realm: realm(),
            address_width: AddressWidth::A1,
            provider_gate: gate,
            authority_domain: AUTH,
            binding_domains: domains,
            challenge_lifetime_us: 3_000_000,
            authority_lease_policy: policy,
            binding_lease_policy: policy,
        })
        .unwrap();
        if !rust_device {
            provision_authority(&mut identity, store, flash);
        }
        // Capture local freshness before any HELLO/Cookie enters the wire.
        let fresh = JoinFreshness::begin(
            &mut identity,
            Principal::new(AUTHORITY).unwrap(),
            Principal::new(DEVICE).unwrap(),
            FRESH,
            TX,
            begin,
        )
        .unwrap();
        let ingress = &*Box::leak(Box::new(Ingress::<FRAME>::new(44).unwrap()));
        let mut adapter = Adapter::<FRAME>::new(44, ingress).unwrap();
        let link = adapter.open_link(0, generation, usize::from(mtu)).unwrap();
        let config = BootstrapConfig {
            owner: 10,
            realm: realm(),
            width: AddressWidth::A1,
            link,
            gate,
            lifetime_us: 3_000_000,
            retry_us: 100_000,
            max_attempts: 120,
        };
        let boot = ProductBootDomains {
            authority: AUTH,
            binding: BIND,
            session: SESSION,
        };
        if rust_device {
            boot.arm_device(store, &mut adapter, config, begin).unwrap();
        } else {
            let mut record = [0; AUTHORITY_RECORD_BYTES];
            assert_eq!(
                identity.validate_authority_storage(store, BIND),
                Err(Error::Config)
            );
            let wrong_realm = BootstrapConfig {
                realm: RealmId::new(777).unwrap(),
                ..config
            };
            assert_eq!(
                boot.arm_authority(
                    store,
                    &mut adapter,
                    wrong_realm,
                    &identity,
                    begin,
                    &mut record
                ),
                Err(Error::Security)
            );
            assert!(adapter.rx_is_quiescent());
            assert_eq!(
                boot.arm_authority(
                    store,
                    &mut adapter,
                    config,
                    &identity,
                    begin + 8_000_001,
                    &mut record
                ),
                Err(Error::Access)
            );
            assert!(adapter.rx_is_quiescent());
            boot.arm_authority(store, &mut adapter, config, &identity, begin, &mut record)
                .unwrap();
        }
        let mut events = Events;
        let mut driver = Driver::new(DriverSubmit::Complete(TerminalOutcome::Success));
        let mut client =
            BootstrapClient::new(config, &adapter, hello_mixed(), FRESH, 77, begin).unwrap();
        let mut listener =
            BootstrapListener::new(config, admission(gate), &adapter, 1_000_000, begin).unwrap();
        let mut now = begin;
        let mut outgoing = None;
        if rust_device {
            client.start(&adapter, now).unwrap();
        }
        loop {
            assert!(now < begin + 20);
            let (_, incoming) = join_step(&mut c, now, outgoing.as_deref());
            if !incoming.is_empty() {
                publish(ingress, link, &incoming, now, 77);
                if rust_device {
                    client.receive(&mut adapter, now).unwrap();
                } else {
                    listener.receive(&mut adapter, &mut events, now).unwrap();
                }
            }
            if rust_device {
                client.retire(&mut adapter, &mut driver, now).unwrap();
                client.drive(&mut adapter, &mut driver, now).unwrap();
            } else {
                listener.retire(&mut adapter, &mut driver, now).unwrap();
                listener.drive(&mut adapter, &mut driver, now).unwrap();
            }
            outgoing = driver.frames.pop();
            driver.tokens.clear();
            now += 1;
            if rust_device {
                if outgoing
                    .as_ref()
                    .is_some_and(|frame| frame[27..29] == [0, 3])
                {
                    client.retire(&mut adapter, &mut driver, now).unwrap();
                    break;
                }
            } else if listener
                .pending(now)
                .is_ok_and(|pending| pending.phase == BootstrapPhase::CookieVerified)
            {
                break;
            }
        }
        let exchange = if rust_device {
            client.auth_exchange(&adapter, AUTHORITY, now).unwrap()
        } else {
            listener.auth_exchange(&adapter, AUTHORITY, now).unwrap()
        };
        let authority = authority_fields(exchange.transcript());
        let mut join = BootstrapJoin::new(exchange, fresh).unwrap();
        assert_eq!(join.device_binding(&identity, now), Err(Error::State));
        let domain = Box::leak(Box::new([SessionDomainRule {
            domain: SESSION,
            peer_principal: if rust_device { AUTHORITY } else { DEVICE },
        }]));
        let security_config = |acl| SecurityConfig {
            runtime_instance: 1,
            owner_instance: 8,
            persistence_business_owner_instance: 22,
            persistence_owner_instance: 3,
            realm: realm(),
            address_width: AddressWidth::A1,
            provider_gate: gate,
            session_domains: domain,
            replay_reservation_lifetime_us: 2000,
            acl,
        };
        let mut early_security = SecurityOwner::<2, 8>::new(security_config(&[])).unwrap();
        if !rust_device {
            join.queue_auth(
                &adapter,
                &mut events,
                BootstrapEvent::AuthorityProof,
                authority,
                signed(BootstrapEvent::AuthorityProof, &authority),
                now,
            )
            .unwrap();
        }
        loop {
            assert!(
                now < begin + 800,
                "C device={c_device}, JOIN stalled at {:?}",
                join.phase()
            );
            let (_, incoming) = join_step(&mut c, now, outgoing.as_deref());
            if !incoming.is_empty() {
                publish(ingress, link, &incoming, now, 77);
                let result = join.receive(&mut adapter, &mut events, now);
                assert!(
                    result.is_ok(),
                    "Rust {:?} incoming opcode {:?} t={now}: {result:?}",
                    join.phase(),
                    &incoming[27..29]
                );
            }
            join.retire(&mut adapter, &mut driver, now).unwrap();
            let t = join.transcript();
            match (rust_device, join.phase()) {
                (true, Phase::AuthorityVerified) => {
                    join.persist_authority(
                        &adapter,
                        &mut identity,
                        &mut IdentityProofs::Transcript(&t),
                        store,
                        ibase(store, AUTH, 1),
                        AuthorityTransitionKind::Initial,
                        signed(Ev::AuthorityProof, &t),
                        now,
                    )
                    .unwrap();
                    drive_media(store, flash, now);
                    assert!(
                        join.finish_durability(
                            &adapter,
                            &mut identity,
                            &mut early_security,
                            store,
                            now
                        )
                        .unwrap()
                    );
                    let t = device_fields(t);
                    join.queue_auth(
                        &adapter,
                        &mut events,
                        Ev::DeviceProof,
                        t,
                        signed(Ev::DeviceProof, &t),
                        now,
                    )
                    .unwrap();
                }
                (false, Phase::DeviceVerified) | (true, Phase::AddressOffered) => {
                    let t = if rust_device { t } else { offer_fields(t) };
                    let proof = signed(Ev::AddressOffer, &t);
                    join.persist_binding(
                        &adapter,
                        &mut identity,
                        &mut IdentityProofs::Transcript(&t),
                        store,
                        ibase(store, BIND, 2),
                        t,
                        proof,
                        now,
                    )
                    .unwrap();
                    drive_media(store, flash, now);
                    assert!(
                        join.finish_durability(
                            &adapter,
                            &mut identity,
                            &mut early_security,
                            store,
                            now
                        )
                        .unwrap()
                    );
                    let evidence = if rust_device {
                        signed(Ev::DeviceCommit, &t)
                    } else {
                        proof
                    };
                    join.publish(&adapter, &identity, &mut events, evidence, now)
                        .unwrap();
                }
                (false, Phase::DeviceCommitted) => {
                    join.publish_final(
                        &adapter,
                        &identity,
                        &mut events,
                        signed(Ev::FinalDurable, &t),
                        now,
                    )
                    .unwrap();
                }
                _ => (),
            }
            if join.phase() == Phase::FinalDurable {
                break;
            }
            join.drive(&mut adapter, &mut driver, now).unwrap();
            outgoing = driver.frames.pop();
            assert!(driver.frames.is_empty());
            driver.tokens.clear();
            now += 1;
        }
        let t = join.transcript();
        let candidate = join_session_candidate(
            t,
            AddressWidth::A1,
            rust_device,
            generation,
            POLICY,
            begin,
            begin + POLICY.lifetime_us,
        )
        .unwrap();
        let service = ServiceId::new(1).unwrap();
        let acl = auth_acl(candidate, service);
        #[cfg(all(feature = "peer-reauth", feature = "native-routed"))]
        let acl = if native.is_some_and(native_test::Case::multi) {
            native_test::multi_acl(acl, candidate, false)
        } else {
            acl
        };
        #[cfg(all(feature = "peer-reauth", feature = "native-routed"))]
        let acl = if native.is_some_and(native_test::Case::one_way) {
            acl.into_iter()
                .filter(|rule| {
                    rule.service != service
                        || rule.protocol_opcode != 0
                        || rule.direction != AccessDirection::Outbound
                })
                .collect()
        } else {
            acl
        };
        let acl = Box::leak(acl.into_boxed_slice());
        #[cfg(feature = "peer-reauth")]
        let successor_acl = &*Box::leak(Box::new(std::array::from_fn(|_| {
            std::cell::OnceCell::new()
        })));
        let mut security = SecurityOwner::<2, 8>::new(security_config(acl)).unwrap();
        let mut crypto = MixedCrypto::new(candidate, Some(signed(Ev::FinalDurable, &t)));
        let mut local_ready = false;
        outgoing = None;
        while now < begin + 1200 {
            let (c_ready, incoming) = join_step(&mut c, now, outgoing.as_deref());
            assert!(incoming.is_empty(), "unexpected frame after FINAL");
            join.retire(&mut adapter, &mut driver, now).unwrap();
            if !local_ready {
                match join.persist_session(
                    &adapter,
                    &identity,
                    &mut security,
                    &mut crypto,
                    store,
                    sbase(store),
                    POLICY,
                    signed(Ev::FinalDurable, &t),
                    now,
                ) {
                    Ok(handle) => {
                        let facts = CurrentFacts {
                            local: candidate.local,
                            peer: candidate.peer,
                            link_generation: candidate.link_generation,
                            policy_generation: candidate.policy_generation,
                            now_us: now,
                        };
                        assert!(join.session(&adapter, &identity, &security, now).is_err());
                        assert!(security.session_get(handle, facts).is_err());
                        assert_eq!(flash.slots[2].witness, 0);
                        drive_media(store, flash, now);
                        assert!(
                            join.finish_durability(
                                &adapter,
                                &mut identity,
                                &mut security,
                                store,
                                now
                            )
                            .unwrap()
                        );
                        assert_eq!(
                            join.session(&adapter, &identity, &security, now)
                                .unwrap()
                                .phase,
                            security::SessionPhase::Active
                        );
                        assert_eq!(flash.slots[2].witness, 1);
                        assert_eq!(
                            security.session_get(handle, facts).unwrap().phase,
                            security::SessionPhase::Active
                        );
                        local_ready = true;
                    }
                    Err(Error::State) if !rust_device => (),
                    Err(e) => panic!("persist local session: {e:?}"),
                }
            }
            if c_ready && local_ready {
                break;
            }
            if !local_ready {
                join.drive(&mut adapter, &mut driver, now).unwrap();
            }
            outgoing = driver.frames.pop();
            assert!(driver.frames.is_empty());
            driver.tokens.clear();
            now += 1;
        }
        assert!(
            local_ready && now < begin + 1200,
            "both local Sessions must independently become ACTIVE"
        );
        assert_eq!(flash.slots[1].witness, 1);
        #[cfg(feature = "peer-reauth")]
        let parents = if let Some(split) = match continuation {
            Continuation::Successor { cut_response } => Some(cut_response),
            #[cfg(feature = "native-routed")]
            Continuation::Native(_) => Some(false),
            Continuation::JoinOnly => None,
        } {
            let device = join.device_binding(&identity, now).unwrap();
            assert!(join.device_binding(&identity, now + 8_000_000).is_err());
            let authority = provision_authority_binding(&mut identity, store, flash, now);
            Some((
                if rust_device {
                    [device, authority]
                } else {
                    [authority, device]
                },
                split,
            ))
        } else {
            None
        };
        writeln!(c.input, "C {now}").unwrap();
        c.input.flush().unwrap();
        assert_eq!(c.line().trim(), "HANDOFF");
        let capability_record = capability_join::record(generation, u32::from(mtu));
        let requirements = capability_join::requirements();
        #[cfg(all(feature = "peer-reauth", feature = "native-routed"))]
        let (capability_record, requirements) =
            if native.is_some_and(native_test::Case::small_class) {
                let mut record = capability_record;
                record.peer.max_message_class = MessageClass::T32;
                let mut required = requirements;
                required.minimum_message_class = MessageClass::T32;
                (record, required)
            } else {
                (capability_record, requirements)
            };
        let (mut runtime, mut peer) = join
            .handoff_capability(
                &adapter,
                &identity,
                &security,
                42,
                capability_record,
                requirements,
                service,
                100_000,
                1000,
                64,
                100_000,
                100_000,
                now,
            )
            .unwrap();
        if rust_device {
            runtime.start(peer, &security, &adapter).unwrap();
        }
        let mut work = SecurityPacketWorkspace::<192>::new();
        let mut ctr = Counter(1);
        let mut hop = Hop(1);
        for i in 1..300 {
            peer.facts.now_us = now + i * 10;
            runtime.retire(&mut adapter, &mut driver, 5).unwrap();
            let frame = driver.frames.pop();
            driver.tokens.clear();
            let (c_selected, incoming) = c.step(peer.facts.now_us, frame.as_deref(), 0);
            if !incoming.is_empty() {
                publish(ingress, link, &incoming, peer.facts.now_us, 77);
                runtime
                    .receive(peer, &mut security, &mut crypto, &mut adapter, &mut work)
                    .unwrap();
            }
            if let (Some(cp), Ok(rp)) = (c_selected, runtime.selected(peer, &security, &adapter)) {
                if incoming.is_empty() && adapter.tx_is_quiescent() {
                    assert_eq!(cp, if c_device { rp.reverse() } else { rp });
                    #[cfg(all(feature = "peer-reauth", feature = "native-routed"))]
                    if let Some(case) = native {
                        let (caps, reference) = native_test::initial_cache(
                            &runtime,
                            peer,
                            &security,
                            &adapter,
                            capability_record,
                        );
                        native_test::exercise(
                            &mut c,
                            config,
                            identity,
                            parents.unwrap().0,
                            store,
                            flash,
                            security,
                            ingress,
                            adapter,
                            crypto,
                            caps,
                            reference,
                            peer,
                            ctr,
                            hop,
                            rust_device,
                            peer.facts.now_us,
                            case,
                        );
                        c.finish();
                        return;
                    }
                    let predecessor = bidirectional(
                        &mut c,
                        ingress,
                        &mut adapter,
                        &mut driver,
                        &mut security,
                        &mut crypto,
                        &mut hop,
                        peer,
                        None,
                    );
                    #[cfg(not(feature = "peer-reauth"))]
                    let _ = (continuation, predecessor);
                    #[cfg(feature = "peer-reauth")]
                    if let Some((parents, split)) = parents {
                        runtime.stop(&mut adapter).unwrap();
                        runtime.retire(&mut adapter, &mut driver, 5).unwrap();
                        assert!(runtime.quiescent(&adapter));
                        assert!(runtime.selected(peer, &security, &adapter).is_err());
                        security.fence(peer.session).unwrap();
                        security.retire_fenced(peer.session).unwrap();
                        reauth_test::exercise(
                            &mut c,
                            config,
                            &identity,
                            parents,
                            store,
                            flash,
                            &mut security,
                            ingress,
                            &mut adapter,
                            &mut driver,
                            &mut crypto,
                            rust_device,
                            mtu,
                            peer.facts.now_us + 5,
                            successor_acl,
                            split,
                            &predecessor,
                        );
                    }
                    c.finish();
                    return;
                }
            }
            runtime
                .drive_with_hop(
                    peer,
                    &mut security,
                    &mut crypto,
                    &mut ctr,
                    Some(&mut hop),
                    &mut adapter,
                    &mut driver,
                    &mut work,
                )
                .unwrap();
        }
        panic!("mixed Capability did not converge after mixed JOIN");
    });
}

#[test]
#[ignore = "requires separately built UCN_MIXED_C_PEER Host executable"]
fn mixed_join_independent_durability_and_capability_both_roles() {
    for device in [true, false] {
        for (device_mtu, authority_mtu) in [(127, 127), (127, 160), (160, 127), (160, 160)] {
            join_and_capability(device, device_mtu, authority_mtu, Continuation::JoinOnly);
        }
    }
}

#[test]
#[cfg(feature = "peer-reauth")]
#[ignore = "requires separately built UCN_MIXED_C_PEER Host executable"]
fn mixed_join_reauth_successor_both_roles() {
    for c_device in [true, false] {
        for (device_mtu, authority_mtu) in [(127, 160), (160, 127)] {
            join_and_capability(
                c_device,
                device_mtu,
                authority_mtu,
                Continuation::Successor {
                    cut_response: false,
                },
            );
        }
    }
}

#[test]
#[cfg(feature = "peer-reauth")]
#[ignore = "requires separately built UCN_MIXED_C_PEER Host executable"]
fn mixed_join_reauth_recovers_either_durable_leader() {
    for c_device in [true, false] {
        join_and_capability(
            c_device,
            127,
            160,
            Continuation::Successor { cut_response: true },
        );
    }
}
