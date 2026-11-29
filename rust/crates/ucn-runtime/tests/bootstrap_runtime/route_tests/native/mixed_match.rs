//! C Native endpoint + opaque C relay, actual Rust Native endpoint. Only
//! the carrier and fixture crypto are substituted.
use super::*;
use std::io::{BufRead, BufReader, Write};
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};
#[cfg(feature = "peer-reauth")]
#[path = "cold_restart.rs"]
mod cold_restart;

struct MeshPeer {
    child: Child,
    input: ChildStdin,
    output: BufReader<ChildStdout>,
}
struct Tick {
    frames: Vec<Vec<u8>>,
    result: i32,
    delivered: usize,
    c1: [usize; 2],
    phase: [u8; 2],
    alternate_frames: usize,
    type_frames: usize,
    discoveries: usize,
    installed_generation: Option<u64>,
    durable_generation: Option<u64>,
    reauth_step: Option<(i32, u8)>,
    h1_publication: Option<(u64, u32)>,
}
impl MeshPeer {
    fn start(mismatch: bool, successor: bool, small_route: bool) -> Self {
        Self::mode(if successor {
            "mesh-successor"
        } else if small_route {
            "mesh-small-route"
        } else if mismatch {
            "mesh-mismatch"
        } else {
            "mesh"
        })
    }
    fn mode(mode: &str) -> Self {
        let mut child =
            Command::new(std::env::var_os("UCN_MIXED_C_MESH").expect("C Native M6 test binary"))
                .arg(mode)
                .stdin(Stdio::piped())
                .stdout(Stdio::piped())
                .spawn()
                .unwrap();
        let mut output = BufReader::new(child.stdout.take().unwrap());
        let mut line = String::new();
        output.read_line(&mut line).unwrap();
        assert_eq!(line.trim(), "READY");
        Self {
            input: child.stdin.take().unwrap(),
            child,
            output,
        }
    }
    fn run(&mut self, op: char, now: u64, frame: &[u8]) -> Tick {
        write!(self.input, "{op} {now} ").unwrap();
        for b in frame {
            write!(self.input, "{b:02x}").unwrap();
        }
        writeln!(self.input).unwrap();
        self.input.flush().unwrap();
        let mut frames = Vec::new();
        loop {
            let mut line = String::new();
            assert!(
                self.output.read_line(&mut line).unwrap() > 0,
                "C relay ended during {op} {now}"
            );
            if let Some(hex) = line.trim().strip_prefix("F ") {
                frames.push(
                    (0..hex.len())
                        .step_by(2)
                        .map(|i| u8::from_str_radix(&hex[i..i + 2], 16).unwrap())
                        .collect(),
                );
                continue;
            }
            let values: Vec<_> = line
                .trim()
                .strip_prefix("T ")
                .unwrap()
                .split_whitespace()
                .collect();
            return Tick {
                frames,
                result: values[0].parse().unwrap(),
                delivered: values[1].parse().unwrap(),
                c1: [values[2].parse().unwrap(), values[3].parse().unwrap()],
                phase: [values[4].parse().unwrap(), values[5].parse().unwrap()],
                alternate_frames: values[6].parse().unwrap(),
                type_frames: values[7].parse().unwrap(),
                discoveries: values[8].parse().unwrap(),
                installed_generation: values.get(9).map(|s| s.parse().unwrap()),
                durable_generation: values.get(10).map(|s| s.parse().unwrap()),
                reauth_step: values
                    .get(11)
                    .map(|s| (s.parse().unwrap(), values[12].parse().unwrap())),
                h1_publication: values
                    .get(13)
                    .map(|s| (s.parse().unwrap(), values[14].parse().unwrap())),
            };
        }
    }
}
impl Drop for MeshPeer {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}

// The pipe may withhold a physically emitted control fragment, but must not
// synthesize signatures, proofs, a successful response, or a successor.
fn routed_reauth_piece(frame: &[u8]) -> Option<(u8, u8, u8, u64)> {
    if frame.len() < 50 || frame[0] != 0x61 || frame[2] & 0xc0 != 0 || frame[7..9] != [0, 0x43] {
        return None;
    }
    // Independent A1 oracle: 13-byte C1 header and a two-byte Opcode.
    let stage = frame[16];
    assert!(stage < 4 && frame[13] == 0 && frame[14] == 0x17 + stage);
    assert_eq!(frame[1], if stage & 1 == 0 { 0x85 } else { 0x89 });
    Some((
        stage,
        frame[17],
        frame[18],
        u64::from_be_bytes(frame[25..33].try_into().unwrap()),
    ))
}

#[derive(Default)]
struct RoutedReauthLoss {
    first: [Option<Vec<u8>>; 4],
    retried: [bool; 4],
    transaction: Option<u64>,
}

impl RoutedReauthLoss {
    fn deliver(&mut self, frame: &[u8]) -> bool {
        let Some((stage, index, count, tx)) = routed_reauth_piece(frame) else {
            return true;
        };
        assert!((3..=4).contains(&count) && index < count);
        let lost_index = if stage == 3 { count - 1 } else { 0 };
        if index != lost_index {
            return true;
        }
        assert_ne!(tx, 0);
        assert_eq!(*self.transaction.get_or_insert(tx), tx);
        let stage = usize::from(stage);
        if let Some(first) = &self.first[stage] {
            assert_eq!(
                &first[13..first.len() - 16],
                &frame[13..frame.len() - 16],
                "retry must preserve the signed fragment body"
            );
            assert_ne!(
                &first[first.len() - 16..first.len() - 12],
                &frame[frame.len() - 16..frame.len() - 12],
                "retry must reserve a fresh Hop sequence"
            );
            self.retried[stage] = true;
            true
        } else {
            self.first[stage] = Some(frame.to_vec());
            false
        }
    }
}

pub(super) struct MeshOriginSigner(pub(super) &'static test_cipher::FixtureOriginProof);
impl MeshOriginSigner {
    fn tag(principal: [u8; 16], message: &[u8]) -> Result<[u8; 16]> {
        let origin = (message.len() == 165 && message.starts_with(b"UCN6-ORIGIN-REAUTH-V1"))
            || (message.len() == 205 && message.starts_with(b"UCN6-ORIGIN-REAUTH-V2"));
        let adjacent = (message.len() == 227 && message.starts_with(b"UCN6-PEER-REAUTH-V2"))
            || (message.len() == 105 && message.starts_with(b"UCN6-PEER-RESTART-WAKE-V1"));
        let endpoint =
            [fixed_binding(0).principal, fixed_binding(2).principal].contains(&principal);
        if !(origin && endpoint
            || adjacent && (endpoint || principal == fixed_binding(1).principal))
        {
            return Err(Error::Security);
        }
        // Deterministic cross-language fixture, NOT a production signer.
        let data = [b"UCN-M6-HOST-ONLY".as_slice(), &principal, message].concat();
        let hash = ucn_digest::sha256(&data, &mut ucn_digest::DigestWorkspace::new());
        Ok(hash[..16].try_into().unwrap())
    }

    fn remember(&self, message: &[u8], response: [u8; 16]) -> Result<()> {
        // Oracle uses the frozen offsets, not either peer's decode/re-encode path.
        let (stage, responder) = if message.starts_with(b"UCN6-PEER-REAUTH-V2") {
            (20, 59..75)
        } else if message.starts_with(b"UCN6-ORIGIN-REAUTH-") {
            (22, 69..85)
        } else {
            return Ok(());
        };
        if message[stage] == 2 {
            let mut challenge = message.to_vec();
            let responder = challenge[responder].try_into().unwrap();
            challenge[stage] = 1;
            let challenge = Self::tag(responder, &challenge)?;
            let digest = ucn_digest::sha256(message, &mut ucn_digest::DigestWorkspace::new());
            let mut bundle = [0; 32];
            bundle[..16].copy_from_slice(&challenge);
            bundle[16..].copy_from_slice(&response);
            self.0.set(Some((digest, bundle)));
        }
        Ok(())
    }
}
impl ucn_security::PeerReauthProvider for MeshOriginSigner {
    fn sign_reauth(&mut self, principal: [u8; 16], input: &[u8], out: &mut [u8]) -> Result<usize> {
        let tag = Self::tag(principal, input)?;
        out.get_mut(..16)
            .ok_or(Error::NoSpace)?
            .copy_from_slice(&tag);
        self.remember(input, tag)?;
        Ok(16)
    }

    fn verify_reauth(&mut self, principal: [u8; 16], input: &[u8], proof: &[u8]) -> Result<()> {
        let tag = Self::tag(principal, input)?;
        if tag != proof {
            return Err(Error::Security);
        }
        self.remember(input, tag)
    }
}

#[cfg(feature = "peer-reauth")]
#[test]
#[ignore = "requires separately built C Native routed Reauth peer"]
fn mixed_msg_m6_relay_autonomous_reauth_after_lost_fragments() {
    for rust_initiator in [false, true] {
        exercise_autonomous_reauth(rust_initiator, OriginTestCase::LostFragments);
    }
}

#[cfg(feature = "peer-reauth")]
#[test]
#[ignore = "requires separately built C Native routed Reauth peer"]
fn mixed_msg_m6_relay_autonomous_reauth_durable_split_after_timeout() {
    for rust_initiator in [false, true] {
        exercise_autonomous_reauth(rust_initiator, OriginTestCase::Split);
    }
}

#[cfg(feature = "peer-reauth")]
#[test]
#[ignore = "requires separately built C Native routed Reauth peer"]
fn mixed_msg_m6_relay_autonomous_reauth_durable_split_missing_history() {
    for rust_initiator in [false, true] {
        exercise_autonomous_reauth(rust_initiator, OriginTestCase::MissingHistory);
    }
}

#[cfg(feature = "peer-reauth")]
#[test]
#[ignore = "requires separately built C Native routed Reauth peer"]
fn mixed_msg_m6_relay_cold_restart_c_initiator() {
    exercise_autonomous_reauth(false, OriginTestCase::ColdC);
}

#[cfg(feature = "peer-reauth")]
#[test]
#[ignore = "requires separately built C Native routed Reauth peer"]
fn mixed_msg_m6_relay_cold_restart_c_invalid_evidence() {
    for case in [OriginTestCase::ColdCMissing, OriginTestCase::ColdCMismatch] {
        exercise_autonomous_reauth(false, case);
    }
}

#[cfg(feature = "peer-reauth")]
#[test]
#[ignore = "requires separately built C Native routed Reauth peer"]
fn mixed_msg_m6_relay_cold_restart_rust_initiator() {
    exercise_autonomous_reauth(true, OriginTestCase::ColdRust);
}

#[cfg(feature = "peer-reauth")]
#[test]
#[ignore = "requires separately built C Native routed Reauth peer"]
fn mixed_msg_m6_relay_cold_restart_rust_missing_evidence() {
    exercise_autonomous_reauth(true, OriginTestCase::ColdRustMissing);
}

#[cfg(feature = "peer-reauth")]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum OriginTestCase {
    LostFragments,
    Split,
    MissingHistory,
    ColdC,
    ColdCMissing,
    ColdCMismatch,
    ColdRust,
    ColdRustMissing,
}

#[cfg(feature = "peer-reauth")]
fn exercise_autonomous_reauth(rust_initiator: bool, case: OriginTestCase) {
    use ucn_runtime::{
        DriveRoutedOriginReauth, RoutedOriginControlPolicy, RoutedOriginControlRoute,
        RoutedOriginReauth, RoutedOriginReauthConfig,
    };
    let mut b = None;
    with_store(|p, m| b = Some(permanent_node_mtu(1, false, 127, p, m)));
    let b = b.unwrap();
    with_store(|persist, media| {
        let cold_reject_c = matches!(
            case,
            OriginTestCase::ColdCMissing | OriginTestCase::ColdCMismatch
        );
        let cold_c = case == OriginTestCase::ColdC || cold_reject_c;
        let cold_rust = matches!(
            case,
            OriginTestCase::ColdRust | OriginTestCase::ColdRustMissing
        );
        let c = permanent_node_origin_fixture(2, false, 127, persist, media, 1, true);
        advertise(b, c);
        let old = c.peers[0].unwrap().session;
        let (ingress, link) = (c.ingress, c.link);
        let candidate = c1_path::endpoint_candidate(2, 0);
        let domain = rules(&[candidate])[0].domain;
        let proof = Box::leak(Box::new(test_cipher::FixtureOriginProof::new(None)));
        let pair = if rust_initiator {
            [fixed_binding(2), fixed_binding(0)]
        } else {
            [fixed_binding(0), fixed_binding(2)]
        };
        let ((mut root, received, outbound, _), _, _sub) = native_root_fixture_with(
            c,
            false,
            0,
            None,
            Some(0),
            Some(([0x19; 32], 4)),
            |route| {
                route
                    .register_origin_reauth_route(RoutedOriginControlRoute {
                        service: ServiceId::new(0x43).unwrap(),
                        pair,
                        policy: RoutedOriginControlPolicy::AllowSignedPlaintext,
                    })
                    .unwrap();
            },
            Some(proof),
        );
        let pub_id = root.commands().publisher(1).unwrap();
        let mut peer = MeshPeer::mode(if cold_rust {
            "mesh-reauth-resp-silent"
        } else if rust_initiator {
            "mesh-reauth-resp"
        } else if cold_c {
            "mesh-reauth-init-cold-silent"
        } else {
            "mesh-reauth-init"
        });
        let config = RoutedOriginReauthConfig {
            predecessor: old,
            domain,
            initiator: rust_initiator,
            transaction: if rust_initiator { 83 } else { 0 },
            nonce: 0x8765_4321,
            timeout_us: 400,
            session_lifetime_us: 1200,
            retry_us: 16,
            max_attempts: 40,
            proof_bytes: 16,
        };
        let mut state = RoutedOriginReauth::new(config).unwrap();
        if cold_rust {
            state.enable_cold_evidence(COLD_EVIDENCE_DOMAIN).unwrap();
        }
        let mut signer = MeshOriginSigner(proof);
        let mut loss = RoutedReauthLoss::default();
        let mut to_rust = VecDeque::new();
        let mut r_sent = false;
        let mut c_admitted = 0;
        let mut c_received = 0;
        let first_tx = if rust_initiator { 83 } else { 81 };
        let final_session = if case == OriginTestCase::LostFragments {
            2
        } else {
            3
        };
        let c_final_record = if case == OriginTestCase::LostFragments || rust_initiator {
            2
        } else {
            3
        };
        let rust_final_record = if case == OriginTestCase::LostFragments || !rust_initiator {
            2
        } else {
            3
        };
        let mut launch = None;
        let mut successor = false;
        let mut rearmed = false;
        let mut second_hello = false;
        let mut lost_response = 0;
        let mut retained_response: [Option<Vec<u8>>; 3] = [None, None, None];
        let mut old_control_reinjected = false;
        let mut c_durable = 1;
        let mut c_active = 1;
        let mut c_reauth = None;
        let mut old_data: Option<Vec<u8>> = None;
        let mut old_confirm: Option<Vec<u8>> = None;
        let mut stale_at = None;
        let mut parked_on_accept_loss = false;
        let mut published_successor = [false; 2];
        for now in 1501..2900 {
            if launch.is_some()
                && !(case == OriginTestCase::MissingHistory && rearmed && !rust_initiator)
            {
                let progress = root.maintain(
                    DriveRoutedOriginReauth {
                        state: &mut state,
                        persistence: persist,
                        store: media,
                        signer: &mut signer,
                        configure_acl: |next: &HandshakeCandidate| {
                            let mut acl = Vec::new();
                            for service in [0x40, 0x41] {
                                for direction in
                                    [AccessDirection::Inbound, AccessDirection::Outbound]
                                {
                                    acl.push(AclRule {
                                        peer_principal: next.peer.principal,
                                        peer_binding_generation: next.peer.generation,
                                        context_fingerprint: next.origin_fingerprint,
                                        service: ServiceId::new(service).unwrap(),
                                        protocol_opcode: 0,
                                        direction,
                                    });
                                }
                            }
                            Ok(Box::leak(acl.into_boxed_slice()) as &'static [AclRule])
                        },
                    },
                    now,
                );
                match progress {
                    Ok(Some(installed)) => {
                        assert_ne!(installed, old);
                        successor = true;
                    }
                    Ok(None) => {}
                    Err(Error::Timeout)
                        if case != OriginTestCase::LostFragments
                            && (!rearmed
                                || case == OriginTestCase::MissingHistory
                                || cold_reject_c) => {}
                    Err(error) => panic!(
                        "unexpected Rust Reauth error at {now}, rearmed={rearmed}: {error:?}"
                    ),
                }
            }
            root.step(now, 48).unwrap();
            root.dispatch(now, 8).unwrap();
            if launch.is_none() && !r_sent {
                r_sent = root.commands().publish(pub_id, &[0x22, 2, 3, 4]).is_ok();
            }
            if launch.is_none()
                && c_received == 1
                && received.0.borrow().len() == 1
                && old_data.is_some()
            {
                assert!(r_sent && old_confirm.is_some());
                launch = Some(now);
                if !rust_initiator {
                    let begin = peer.run('a', now, &[]);
                    assert_eq!(begin.result, 0);
                    to_rust.extend(begin.frames.into_iter().filter(|p| loss.deliver(p)));
                }
            }
            if case != OriginTestCase::LostFragments
                && !rearmed
                && launch.is_some_and(|at| now >= at + 480)
            {
                assert!(!successor && c_active == 1 && lost_response >= 3);
                let read_back = |store: &Store<'_>| {
                    let mut bytes = [0; 192];
                    let n = store.copy_body(domain, &mut bytes).unwrap();
                    ucn_security::decode_session_record(&bytes[..n])
                        .unwrap()
                        .2
                        .session_generation
                        .get()
                };
                assert_eq!(read_back(persist), if rust_initiator { 2 } else { 1 });
                assert_eq!(c_durable, if rust_initiator { 1 } else { 2 });
                if rust_initiator {
                    assert_eq!(
                        root.commands().publish(pub_id, &[0x22, 2, 3, 4]),
                        Err(Error::Access),
                        "the side already fenced must not reopen the old session"
                    );
                } else {
                    assert_eq!(
                        peer.run('p', now, &[]).result,
                        -7,
                        "the side already fenced must not reopen the old session"
                    );
                }
                let missing_c = case == OriginTestCase::MissingHistory && rust_initiator;
                let missing_rust = case == OriginTestCase::MissingHistory && !rust_initiator;
                if missing_c {
                    assert_eq!(peer.run('k', now, &[]).result, 0);
                }
                if cold_reject_c {
                    let fault = if case == OriginTestCase::ColdCMissing {
                        'd'
                    } else {
                        'x'
                    };
                    assert_eq!(peer.run(fault, now, &[]).result, 0);
                }
                let b = peer.run(if cold_c { 'z' } else { 'b' }, now, &[]);
                assert_eq!(
                    b.result == 0,
                    !missing_c && !cold_reject_c,
                    "C cold boot/rearm may not guess history"
                );
                if cold_c {
                    assert_eq!(
                        b.delivered, 0,
                        "the restarted application has a fresh delivery counter"
                    );
                    assert_ne!(
                        b.installed_generation,
                        Some(1),
                        "cold boot may never load generation 1"
                    );
                    if case == OriginTestCase::ColdC {
                        assert_eq!(b.h1_publication, Some((1, 0)));
                    }
                    assert_ne!(
                        b.installed_generation,
                        Some(2),
                        "cold boot may never load generation 2"
                    );
                }
                if cold_rust {
                    assert!(
                        b.frames.is_empty(),
                        "survivor emits nothing before new Hello"
                    );
                    assert_eq!(
                        persist
                            .domain_get(COLD_EVIDENCE_DOMAIN)
                            .unwrap()
                            .record_generation,
                        1
                    );
                    // From this point neither the first root, coordinator, crypto
                    // scratch, nor its counters are passed to the reboot helper.
                    let mut volatile = Some((root, state));
                    assert!(volatile.take().is_some());
                    return cold_restart::exercise(
                        &mut peer,
                        media,
                        domain,
                        now,
                        case == OriginTestCase::ColdRustMissing,
                        &[old_data.take().unwrap(), old_confirm.take().unwrap()],
                        &retained_response
                            .map(|part| part.expect("all prior V1 Response fragments")),
                    );
                }
                second_hello |= b.frames.iter().any(|frame|
                    matches!(routed_reauth_piece(frame), Some((0, _, 4, tx)) if tx == first_tx + 1));
                to_rust.extend(b.frames);
                let tx = if rust_initiator { 84 } else { 0 };
                if missing_rust {
                    // Keep the same Native Root and durable store, but no previous
                    // authenticated coordinator state may authorize a recovery.
                    state = RoutedOriginReauth::new(config).unwrap();
                    assert!(state.rearm_recovery(tx, 0x1234_7654, now).is_err());
                } else {
                    state
                        .rearm_recovery(tx, 0x1234_7654, now)
                        .expect("retained exact history must rearm after retirement");
                }
                rearmed = true;
                for piece in &mut retained_response {
                    let old_piece = piece.take().expect("incomplete captured V1 Response");
                    if rust_initiator {
                        assert!(peer.run('r', now, &old_piece).frames.is_empty());
                    } else {
                        to_rust.push_back(old_piece);
                    }
                }
                old_control_reinjected = true;
            }
            if successor
                && c_active == u64::from(final_session)
                && c_durable == c_final_record
                && stale_at.is_none()
            {
                for packet in [old_data.take().unwrap(), old_confirm.take().unwrap()] {
                    to_rust.extend(peer.run('o', now, &packet).frames);
                }
                stale_at = Some(now);
            }
            let after_stale = stale_at.is_some_and(|at| now - at >= 24);
            if stale_at.is_some() && !published_successor[0] {
                assert_eq!(
                    received.0.borrow().len(),
                    1,
                    "old data escaped before any new publish"
                );
            }
            if after_stale && !published_successor[1] {
                published_successor[1] = root.commands().publish(pub_id, &[0x22, 6, 7, 8]).is_ok();
            }
            let publish =
                (launch.is_none() && c_admitted < 2) || (after_stale && !published_successor[0]);
            let row = peer.run(if publish { 'p' } else { 's' }, now, &[]);
            if publish && row.result == 0 {
                if launch.is_some() {
                    published_successor[0] = true;
                } else {
                    c_admitted += 1;
                }
            }
            c_received = row.delivered;
            c_durable = row
                .durable_generation
                .expect("C persistence fixture reports actual witness");
            c_active = row.installed_generation.unwrap_or(1);
            c_reauth = row.reauth_step;
            if cold_c && rearmed {
                assert!(!matches!(row.installed_generation, Some(1 | 2)));
            }
            if case == OriginTestCase::LostFragments && loss.first[3].is_some() && !loss.retried[3]
            {
                let (responded, initiator_installed) = if rust_initiator {
                    (c_active == 2, successor)
                } else {
                    (successor, c_active == 2)
                };
                assert!(!initiator_installed, "last Accept fragment has not arrived");
                parked_on_accept_loss |= responded;
            }
            let mut deliver = |frame: &[u8]| {
                if case == OriginTestCase::LostFragments {
                    return loss.deliver(frame);
                }
                match routed_reauth_piece(frame) {
                    Some((2, index, count, tx)) if tx == first_tx => {
                        assert_eq!(count, 3);
                        lost_response += 1;
                        if !rearmed {
                            retained_response[usize::from(index)] = Some(frame.to_vec());
                        }
                        false
                    }
                    Some((0, _, 4, tx)) if tx == first_tx + 1 => {
                        second_hello = true;
                        true
                    }
                    _ => true,
                }
            };
            for frame in row.frames {
                if launch.is_none() && frame[0] == 0x61 && frame.len() == 101 && frame[14] == 2 {
                    old_confirm = Some(frame.clone());
                }
                if launch.is_none()
                    && frame[0] == 0x61
                    && frame.len() == 49
                    && received.0.borrow().len() == 1
                {
                    old_data = Some(frame);
                    continue;
                }
                if frame[0] == 0x61 && routed_reauth_piece(&frame).is_none() {
                    assert!(matches!(frame.len(), 49 | 101), "ordinary wire size drift");
                }
                if deliver(&frame) {
                    to_rust.push_back(frame);
                }
            }
            for (locator, frame) in core::mem::take(&mut *outbound.borrow_mut()) {
                assert_eq!(locator, 101);
                if frame[0] == 0x61 && routed_reauth_piece(&frame).is_none() {
                    assert!(matches!(frame.len(), 49 | 101), "ordinary wire size drift");
                }
                if deliver(&frame) {
                    assert!(peer.run('r', now, &frame).frames.is_empty());
                }
            }
            if let Some(frame) = to_rust.pop_front() {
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
            if after_stale
                && c_received == if cold_c { 1 } else { 2 }
                && received.0.borrow().len() == 2
            {
                assert!(published_successor == [true, true] && successor);
                if case == OriginTestCase::LostFragments {
                    assert!(
                        parked_on_accept_loss,
                        "responder must be able to retry after its own cutover"
                    );
                    assert_eq!(
                        loss.retried, [true; 4],
                        "every handshake stage must have recovered after loss"
                    );
                } else {
                    assert!(
                        rearmed && second_hello && old_control_reinjected && lost_response >= 3
                    );
                }
                assert_eq!(
                    persist.domain_get(domain).unwrap().record_generation,
                    rust_final_record
                );
                let mut bytes = [0; 192];
                let n = persist.copy_body(domain, &mut bytes).unwrap();
                let (_, _, durable) = ucn_security::decode_session_record(&bytes[..n]).unwrap();
                assert_eq!(durable.session_generation.get(), final_session);
                assert_eq!(durable.origin_tx.key_generation, final_session);
                assert_eq!(durable.origin_rx.key_generation, final_session);
                assert_eq!(c_durable, c_final_record);
                if case == OriginTestCase::ColdC {
                    assert_eq!(row.h1_publication, Some((2, 2)));
                }
                return;
            }
            if case == OriginTestCase::MissingHistory && launch.is_some_and(|at| now > at + 650) {
                assert!(rearmed && second_hello && !successor && c_active == 1);
                assert_eq!(
                    persist.domain_get(domain).unwrap().record_generation,
                    if rust_initiator { 2 } else { 1 }
                );
                assert_eq!(c_durable, if rust_initiator { 1 } else { 2 });
                assert_eq!((c_received, received.0.borrow().len()), (1, 1));
                return;
            }
            if cold_reject_c && launch.is_some_and(|at| now > at + 650) {
                assert!(rearmed && !second_hello && !successor);
                assert_eq!(persist.domain_get(domain).unwrap().record_generation, 1);
                assert_eq!(c_durable, 2);
                assert_eq!((c_received, received.0.borrow().len()), (0, 1));
                return;
            }
        }
        panic!(
            "autonomous Reauth {case:?} did not resume original handles: C init={} first={launch:?} rearmed={rearmed} durable={c_durable} active={c_active} state={c_reauth:?} rust_cutover={successor} c_rx={c_received} rust_rx={} retried={:?}",
            !rust_initiator,
            received.0.borrow().len(),
            loss.retried
        );
    });
}

#[test]
#[ignore = "requires separately built C Native routed test peer"]
fn mixed_msg_m6_relay_native_both_directions() {
    exercise(false, true, false, None);
}

#[test]
#[ignore = "requires separately built C Native routed test peer"]
fn mixed_msg_m6_relay_equal_length_unequal_fingerprint() {
    exercise(true, false, false, None);
}

#[test]
#[ignore = "requires separately built C Native routed test peer"]
fn mixed_msg_m6_relay_undersized_route_triggers_bounded_discovery() {
    exercise(false, false, true, None);
}

#[test]
#[ignore = "requires separately built C Native routed test peer"]
fn mixed_msg_m6_relay_successor_rejects_retained_origin_and_late_confirmation() {
    let old = exercise(false, false, false, None);
    assert!(!old.business.is_empty() && !old.confirm.is_empty());
    exercise(false, false, false, Some(&old));
}

#[test]
#[ignore = "requires separately built C Native routed test peer"]
fn mixed_msg_m6_relay_hot_handoff_keeps_live_roots_and_handles() {
    use ucn_runtime::{RoutedOriginControl, RoutedOriginHandoff};
    check_c_held_origin_blocks_the_batch();
    let mut b = None;
    with_store(|p, m| b = Some(permanent_node_mtu(1, false, 127, p, m)));
    let b = b.unwrap();
    with_store(|p, m| {
        let c = permanent_node_mtu(2, false, 127, p, m);
        advertise(b, c);
        let old = c.peers[0].unwrap().session;
        let link = c.link;
        let ingress = c.ingress;
        let ((mut root, received, outbound, _), _, _original_sub) =
            native_root_fixture(c, false, 0, None, Some(0), Some(([0x19; 32], 4)));
        let publisher = root.commands().publisher(1).unwrap();
        let sample = [0x22, 0x11, 0, 0];
        let mut peer = MeshPeer::mode("mesh-hot");
        let mut incoming = VecDeque::new();
        let mut c_sent = false;
        let mut rust_sent = false;
        let mut c_received = 0;
        let mut old_data = None;
        let mut old_confirm = None;
        // Host cable forwards only real Adapter bursts. All endpoints, Replay,
        // Native queues, and the C relay stay in their original running Roots.
        let cable = |peer: &mut MeshPeer, incoming: &mut VecDeque<Vec<u8>>, now| {
            for (locator, frame) in core::mem::take(&mut *outbound.borrow_mut()) {
                assert_eq!(locator, 101);
                if frame[0] == 0x61 {
                    assert!(matches!(frame.len(), 49 | 101));
                }
                assert!(peer.run('r', now, &frame).frames.is_empty());
            }
            if let Some(frame) = incoming.pop_front() {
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
        };
        let mut now = 1500;
        while now < 1950 {
            now += 1;
            root.step(now, 48).unwrap();
            root.dispatch(now, 8).unwrap();
            let row = peer.run(if c_sent { 's' } else { 'p' }, now, &[]);
            c_sent |= row.result == 0;
            c_received = row.delivered;
            for frame in row.frames {
                if frame[0] == 0x61 && frame.len() == 101 && frame[14] == 2 {
                    old_confirm = Some(frame.clone());
                }
                incoming.push_back(frame);
            }
            cable(&mut peer, &mut incoming, now);
            rust_sent |= !rust_sent && root.commands().publish(publisher, &sample).is_ok();
            if c_sent && c_received == 1 && received.0.borrow().len() == 1 {
                break;
            }
        }
        assert!(c_sent && rust_sent);
        assert_eq!((c_received, received.0.borrow().len()), (1, 1));
        let old_confirm = old_confirm.expect("first valid generation-1 CONFIRM");
        let staging_ran = Cell::new(false);
        let premature = root.maintain(
            RoutedOriginHandoff::new(
                old,
                |_: &mut SecurityOwner<'_, 4, 8>,
                 _: &mut test_cipher::TestCrypto,
                 _: &mut Counters| {
                    staging_ran.set(true);
                    Ok(old)
                },
            ),
            now,
        );
        assert!(premature.is_err() && !staging_ran.get());

        // A second old data frame reaches the Rust Driver ingress and Native
        // queue, but is not dispatched; a third is deliberately never received.
        let mut queued = false;
        let mut old_publish_count = 0;
        for _ in 0..48 {
            now += 1;
            root.step(now, 48).unwrap();
            let need_publish = old_publish_count == 0 || (old_publish_count == 1 && queued);
            let row = peer.run(if need_publish { 'p' } else { 's' }, now, &[]);
            old_publish_count += usize::from(row.result == 0);
            for frame in row.frames {
                if frame[0] == 0x61 && frame.len() == 49 {
                    if queued {
                        old_data = Some(frame);
                        continue;
                    }
                    queued = true;
                }
                incoming.push_back(frame);
            }
            cable(&mut peer, &mut incoming, now);
            if old_data.is_some() {
                break;
            }
        }
        let old_data = old_data.expect("fresh old data retained before delivery");
        assert!(queued);
        now += 1;
        root.step(now, 48).unwrap();
        // Another old application TX was accepted before fencing but has not
        // been visited by the scheduler. The retirement ledger must cancel it.
        root.commands().publish(publisher, &sample).unwrap();
        assert_eq!(peer.run('f', now, &[]).result, 0);
        root.maintain(RoutedOriginControl::Fence(old), now).unwrap();
        assert_eq!(root.dispatch(now, 8).unwrap(), 0);
        assert_eq!(
            root.commands().publish(publisher, &sample),
            Err(Error::Access)
        );
        assert_eq!(peer.run('p', now, &[]).result, -7);
        let mut both_drained = false;
        for _ in 0..48 {
            now += 1;
            root.step(now, 48).unwrap();
            let row = peer.run('d', now, &[]);
            for frame in row.frames {
                incoming.push_back(frame);
            }
            cable(&mut peer, &mut incoming, now);
            if row.result == 0
                && root
                    .maintain(RoutedOriginControl::Drained(old), now)
                    .unwrap()
            {
                both_drained = true;
                break;
            }
        }
        assert!(both_drained);
        let partial = peer.run('x', now, &[]);
        assert_ne!(
            partial.result, 0,
            "C must not publish an incomplete successor"
        );
        assert_eq!(peer.run('p', now, &[]).result, -7);
        let rejected = root.maintain(
            RoutedOriginHandoff::new(
                old,
                |_: &mut SecurityOwner<'_, 4, 8>,
                 _: &mut test_cipher::TestCrypto,
                 _: &mut Counters| Ok(old),
            ),
            now,
        );
        assert!(
            rejected.is_err(),
            "a retired handle is not a durable successor"
        );
        assert_eq!(
            root.commands().publish(publisher, &sample),
            Err(Error::Access)
        );

        let mut successor = c1_path::endpoint_candidate(2, 0);
        successor.session_generation = PeerSessionGeneration::new(2).unwrap();
        successor.origin_tx.key_generation = 2;
        successor.origin_rx.key_generation = 2;
        successor.origin_fingerprint = Fingerprint::new([24; 16]).unwrap();
        successor.hop_fingerprint = Fingerprint::new([25; 16]).unwrap();
        successor.transcript_digest = [26; 32];
        let new = root
            .maintain(
                RoutedOriginHandoff::new(
                    old,
                    |security: &mut SecurityOwner<'static, 4, 8>,
                     _: &mut test_cipher::TestCrypto,
                     counters: &mut Counters| {
                        let h = persisted_match_origin(security, p, m, successor, now);
                        counters.0.push((h, Counter(1), Hop(1), OriginCounter(1)));
                        Ok(h)
                    },
                ),
                now,
            )
            .unwrap();
        assert_ne!(new, old);
        // Raw sibling is not type-gated at enqueue. Queue it in the fenced
        // window without a scheduler visit; it must not borrow the new keys.
        assert_eq!(peer.run('g', now, &[]).result, 0);
        let cutover = peer.run('u', now, &[]);
        assert_eq!(cutover.result, 0);
        let raw =
            |frame: &[u8]| frame.first() == Some(&0x61) && frame.get(7..9) == Some(&[0, 0x42][..]);
        assert!(!cutover.frames.iter().any(|p| raw(p)));
        incoming.extend(cutover.frames);
        assert_eq!(
            root.commands().publish(publisher, &sample),
            Err(Error::Access)
        );
        let epoch_start = now;
        let mut held = None;
        let mut request_seen = false;
        let mut stale_count = 0;
        let mut recovered = false;
        c_sent = false;
        rust_sent = false;
        while now < 2420 {
            now += 1;
            root.step(now, 48).unwrap();
            root.dispatch(now, 8).unwrap();
            assert!(received.0.borrow().len() <= 2);
            for (locator, frame) in core::mem::take(&mut *outbound.borrow_mut()) {
                assert_eq!(locator, 101);
                if frame[0] == 0x61 && frame.len() == 101 && frame[14] == 1 {
                    assert_eq!(frame[25..29], [0, 0, 0, 2]);
                    request_seen = true;
                }
                assert!(peer.run('r', now, &frame).frames.is_empty());
            }
            let mut emitted = Vec::new();
            if now == epoch_start + 40 || now == epoch_start + 50 || now == epoch_start + 60 {
                assert!(
                    request_seen,
                    "actual successor request must have been physically submitted"
                );
                let (op, input) = if now == epoch_start + 40 {
                    ('o', old_data.as_slice())
                } else if now == epoch_start + 50 {
                    ('o', old_confirm.as_slice())
                } else {
                    ('l', &[][..])
                };
                emitted.extend(peer.run(op, now, input).frames);
            }
            let quarantine = now < epoch_start + 130;
            if now == epoch_start + 130 {
                assert_eq!(stale_count, 3);
                assert_eq!(
                    received.0.borrow().len(),
                    1,
                    "queued or stale old frame escaped retirement"
                );
                assert_eq!(
                    root.commands().publish(publisher, &sample),
                    Err(Error::Access)
                );
                incoming.push_back(held.take().expect("real successor confirmation withheld"));
            }
            let row = peer.run(if c_sent || quarantine { 's' } else { 'p' }, now, &[]);
            c_sent |= !quarantine && row.result == 0;
            c_received = row.delivered;
            for frame in emitted.into_iter().chain(row.frames) {
                assert!(
                    !raw(&frame),
                    "pre-cutover Raw command escaped onto the successor"
                );
                if frame[0] == 0x61 && frame.len() == 101 && frame[14] == 2 && quarantine {
                    if frame[25..29] == [0, 0, 0, 2] {
                        held = Some(frame);
                        continue;
                    }
                    stale_count += 1;
                } else if frame[0] == 0x61 && frame.len() == 49 && quarantine {
                    stale_count += 1;
                }
                incoming.push_back(frame);
            }
            // This visit only feeds RX; we already delivered the Rust outbox
            // above so the carrier cannot accidentally send duplicate frames.
            cable(&mut peer, &mut incoming, now);
            if !quarantine && !rust_sent {
                rust_sent = root.commands().publish(publisher, &sample).is_ok();
            }
            if c_received == 2 && received.0.borrow().len() == 2 {
                recovered = true;
                break;
            }
        }
        assert!(
            recovered && c_sent && rust_sent,
            "same-root successor did not restore both directions (C={c_received}, Rust={})",
            received.0.borrow().len()
        );
        assert_eq!(
            &received.0.borrow()[1].payload[..4],
            &[0x11, 0x22, 0x33, 0x44]
        );
        assert_eq!(peer.run('g', now, &[]).result, 0);
        assert!(
            (1..=48).any(|offset| peer
                .run('s', now + offset, &[])
                .frames
                .iter()
                .any(|p| raw(p))),
            "a new Raw command must traverse the same route and ACL after cutover"
        );
    });
}

fn check_c_held_origin_blocks_the_batch() {
    // UNKNOWN intentionally fences the bearer too. Keep this check separate
    // from the two live roots that must retain their unchanged Hops.
    let mut peer = MeshPeer::mode("mesh-hot");
    for (step, (op, result)) in [
        ('h', 0),
        ('s', -8),
        ('s', -8),
        ('f', 0),
        ('d', -8),
        ('u', -8),
        ('v', 0),
        ('d', 0),
        ('x', -7),
        ('u', 0),
    ]
    .into_iter()
    .enumerate()
    {
        assert_eq!(
            peer.run(op, 1501 + u64::try_from(step).unwrap(), &[])
                .result,
            result,
            "physical holder/retirement step {op}"
        );
    }
}

fn persisted_match_origin(
    security: &mut SecurityOwner<'static, 4, 8>,
    p: &mut Store<'_>,
    m: &mut MeshMedia,
    candidate: HandshakeCandidate,
    now: u64,
) -> SessionHandle {
    let domain = rules(&[candidate])[0].domain;
    let mut record = [0; flash::BODY];
    let size = p.copy_body(domain, &mut record).unwrap();
    let base = DurabilityBase::from_view(
        1,
        22,
        p.domain_get(domain).unwrap(),
        &record[..size],
        100_000,
        u32::try_from(domain.id).unwrap(),
        &mut CodecWorkspace::new(),
    )
    .unwrap();
    let facts = CurrentFacts {
        local: candidate.local,
        peer: candidate.peer,
        link_generation: candidate.link_generation,
        policy_generation: candidate.policy_generation,
        now_us: now,
    };
    let (session, requirement) = security
        .prepare_static_session(
            &mut ReauthCrypto::for_candidate(candidate),
            candidate,
            HandshakeProof { bytes: b"initial" },
            base,
            facts,
        )
        .unwrap();
    let rules: Vec<_> = [0x40, 0x41]
        .into_iter()
        .flat_map(|svc| {
            [AccessDirection::Inbound, AccessDirection::Outbound].map(move |direction| AclRule {
                peer_principal: candidate.peer.principal,
                peer_binding_generation: candidate.peer.generation,
                context_fingerprint: candidate.origin_fingerprint,
                service: ServiceId::new(svc).unwrap(),
                protocol_opcode: 0,
                direction,
            })
        })
        .collect();
    security
        .bind_session_acl(session, Box::leak(rules.into_boxed_slice()))
        .unwrap();
    let handle = p.submit(&requirement.persistence_request(), now).unwrap();
    security.bind_persistence(session, handle).unwrap();
    pump(p, m, now);
    security
        .activate(session, handle, p.proof_get(handle).unwrap(), facts)
        .unwrap();
    p.proof_retire(handle).unwrap();
    session
}

#[derive(Default)]
struct Retained {
    business: Vec<u8>,
    confirm: Vec<u8>,
}

fn exercise(mismatch: bool, switch: bool, small_route: bool, old: Option<&Retained>) -> Retained {
    let c = if old.is_some() {
        let mut pair = core::array::from_fn::<_, 2, _>(|index| {
            let mut result = None;
            with_store(|p, m| result = Some(permanent_node_origin(index + 1, false, 127, p, m, 2)));
            result.unwrap()
        });
        let [b, c] = &mut pair;
        advertise(b, c);
        let [_, c] = pair;
        c
    } else {
        let [_, _, c] = permanent_nodes_mtu(false, 127);
        c
    };
    let (ingress, link) = (c.ingress, c.link);
    let ((mut root, received, outbound, _), _, _) =
        native_root_fixture(c, false, 0, None, Some(0), Some(([0x19; 32], 4)));
    let publisher = root.commands().publisher(1).unwrap();
    let mut peer = MeshPeer::start(mismatch, old.is_some(), small_route);
    assert_eq!(
        root.commands().publish(publisher, &[0x22, 0x11, 0, 0]),
        Err(Error::Access)
    );
    let mut incoming = VecDeque::new();
    let mut ready = [false; 2];
    let mut ingress_count = [0; 2];
    let mut outbound_count = [0; 2];
    let mut delivery = 0;
    let mut relayed = [0; 2];
    let mut rejects_received = 0;
    let mut c0 = [0; 2];
    let mut kinds = [[0; 4]; 2];
    let mut phase = [0; 2];
    let mut result = 0;
    let mut first_delivery = None;
    let mut switched = None;
    let mut alternate_frames = 0;
    let mut type_frames = 0;
    let mut discoveries = 0;
    let mut retained = Retained::default();
    let mut stale_transited = [0; 2];
    let mut held_confirmation = None;
    let mut request_at = None;
    for now in 1501..2400 {
        root.step(now, 48).unwrap();
        root.dispatch(now, 8).unwrap();
        for (to, frame) in core::mem::take(&mut *outbound.borrow_mut()) {
            assert_eq!(to, 101);
            if frame[0] == 0x60 {
                c0[0] += 1;
            }
            if frame[0] == 0x61 {
                assert_eq!(&frame[3..7], &[0, 9, 0, 7]);
                assert!(matches!(frame.len(), 49 | 101));
                outbound_count[usize::from(frame.len() == 49)] += 1;
                if frame.len() == 101 {
                    kinds[0][usize::from(frame[14])] += 1;
                }
                if frame.len() == 101 && frame[14] == 1 {
                    request_at.get_or_insert(now);
                }
            }
            assert!(peer.run('r', now, &frame).frames.is_empty());
        }
        if switch && first_delivery.is_some_and(|t| now == t + 200) {
            let row = peer.run('w', now, &[]);
            assert_eq!(row.phase, [2, 2]);
            assert_eq!(row.alternate_frames, 0);
            switched = Some(row.type_frames);
            assert!(row.frames.is_empty());
            ready = [false; 2];
        }
        let elapsed = request_at.map_or(0, |start| now - start);
        let quarantine = old.is_some() && elapsed < 170;
        let mut injected_frames = Vec::new();
        if let Some(old) = old {
            // Wait beyond the first C0 discovery and actual request submission.
            let injection = match elapsed {
                16 => Some(('o', old.business.as_slice())),
                32 => Some(('o', old.confirm.as_slice())),
                48 => Some(('l', &[][..])),
                _ => None,
            };
            if let Some((op, frame)) = injection {
                assert!(
                    kinds[0][1] > 0,
                    "no new request reached Driver before stale confirmation"
                );
                let injected = peer.run(op, now, frame);
                injected_frames = injected.frames;
            }
            if elapsed == 170 {
                assert_eq!(
                    stale_transited,
                    [1, 2],
                    "stale frames never traversed relay"
                );
                assert!(received.0.borrow().is_empty());
                assert_eq!(
                    root.commands().publish(publisher, &[0x22, 0x11, 0, 0]),
                    Err(Error::Access)
                );
                incoming.push_back(held_confirmation.take().expect("held new confirmation"));
            }
        }
        let row = peer.run(if ready[0] || quarantine { 's' } else { 'p' }, now, &[]);
        if !ready[0] && !quarantine {
            ready[0] = row.result == 0;
        }
        delivery = row.delivered;
        relayed = row.c1;
        phase = row.phase;
        result = row.result;
        alternate_frames = row.alternate_frames;
        type_frames = row.type_frames;
        discoveries = row.discoveries;
        for frame in injected_frames.into_iter().chain(row.frames) {
            if frame[0] == 0x60 {
                c0[1] += 1;
            }
            if frame[0] == 0x61 {
                assert_eq!(&frame[3..7], &[0, 7, 0, 9]);
                assert!(matches!(frame.len(), 49 | 101));
                assert_eq!(
                    frame[2] & 63,
                    if switched.is_some() { 6 } else { 7 },
                    "relay path must consume hops"
                );
                if quarantine && frame.len() == 49 {
                    stale_transited[0] += 1;
                    incoming.push_back(frame);
                    continue;
                }
                if quarantine && frame.len() == 101 && frame[14] == 2 {
                    if frame[25..29] == [0, 0, 0, 1] {
                        stale_transited[1] += 1;
                        incoming.push_back(frame);
                    } else {
                        // Keep the latest valid confirmation above the RX
                        // sequence window; release only after the negative gate.
                        held_confirmation = Some(frame);
                    }
                    continue;
                }
                if frame.len() == 49 {
                    retained.business.clone_from(&frame);
                }
                if frame.len() == 101 && frame[14] == 2 {
                    retained.confirm.clone_from(&frame);
                }
                ingress_count[usize::from(frame.len() == 49)] += 1;
                if frame.len() == 101 && frame[14] == 3 {
                    rejects_received += 1;
                }
                if frame.len() == 101 {
                    kinds[1][usize::from(frame[14])] += 1;
                }
            }
            incoming.push_back(frame);
        }
        if let Some(frame) = incoming.pop_front() {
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
        if !ready[1] && !quarantine {
            ready[1] = root
                .commands()
                .publish(publisher, &[0x22, 0x11, 0, 0])
                .is_ok();
        }
        if delivery > 0 && !received.0.borrow().is_empty() {
            first_delivery.get_or_insert(now);
            if !switch || (delivery == 2 && received.0.borrow().len() == 2) {
                break;
            }
        }
    }
    if small_route {
        assert!(
            discoveries > 0 && discoveries <= 6,
            "C M6 demand did not run bounded Route discovery: {discoveries}"
        );
    }
    assert!(
        relayed[1] > 1 && ingress_count[0] > 0 && outbound_count[0] > 0,
        "control did not transit, relayed={relayed:?}, in={ingress_count:?}, out={outbound_count:?}, C0={c0:?}"
    );
    if mismatch {
        assert!(
            rejects_received > 0,
            "mismatch did not actually reach the far-end type gate"
        );
        assert_eq!(ready, [false; 2]);
        assert_eq!(delivery, 0);
        assert!(received.0.borrow().is_empty());
        assert_eq!([ingress_count[1], outbound_count[1]], [0, 0]);
    } else {
        assert_eq!(
            ready, [true; 2],
            "C phases {phase:?}; kinds={kinds:?}, delivery={delivery}, result={result}"
        );
        let samples = if switch { 2 } else { 1 };
        assert_eq!(delivery, samples);
        let received = received.0.borrow();
        assert_eq!(received.len(), samples);
        assert_eq!(&received[0].payload[..4], &[0x11, 0x22, 0x33, 0x44]);
        assert_eq!(received[0].principal, Some([0x11; 16]));
        assert_eq!([ingress_count[1], outbound_count[1]], [samples, samples]);
        if switch {
            assert_eq!(alternate_frames, 2);
            assert_eq!(switched, Some(type_frames), "switch cannot restart M6");
            assert!(received[1].origin_sequence > received[0].origin_sequence);
        }
    }
    retained
}
