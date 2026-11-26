//! Host-only mixed Capability test. Peers share a test trust profile, not an
//! Adapter, counter, Security Owner, or Capability Owner.
use super::*;
use std::io::{BufRead, BufReader, Write};
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};
use ucn_adapter::product_uart::{CARRIER_MAX, Receive, Rx, encode};
use ucn_capability::{MessageClass, ProfileSelect, decode_profile_select};

#[path = "mixed_join.rs"]
mod mixed_join;

const FRAME: usize = 160;

fn hex(bytes: &[u8]) -> String {
    use std::fmt::Write as _;
    bytes.iter().fold(String::new(), |mut s, b| {
        write!(s, "{b:02x}").unwrap();
        s
    })
}
fn unhex(s: &str) -> Vec<u8> {
    if s == "-" {
        return Vec::new();
    }
    assert_eq!(s.len() % 2, 0);
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
        .collect()
}

fn decode_carrier_hex(s: &str) -> Vec<u8> {
    let bytes = unhex(s);
    if bytes.is_empty() {
        return bytes;
    }
    let mut rx = Rx::new();
    let (&last, prefix) = bytes.split_last().unwrap();
    assert_eq!(bytes[0], 0xc0, "peer issued unframed UART data");
    for &byte in prefix {
        assert_eq!(rx.push(byte), Receive::More);
    }
    let Receive::Frame(frame) = rx.push(last) else {
        panic!("peer emitted an invalid UART carrier");
    };
    frame.to_vec()
}

struct CPeer {
    child: Child,
    input: ChildStdin,
    output: BufReader<ChildStdout>,
}

impl CPeer {
    fn spawn(c_device: bool, device_mtu: u16, authority_mtu: u16, stall_owner: bool) -> Self {
        Self::spawn_mode("mixed", c_device, device_mtu, authority_mtu, stall_owner)
    }
    fn spawn_mode(
        mode: &str,
        c_device: bool,
        device_mtu: u16,
        authority_mtu: u16,
        stall_owner: bool,
    ) -> Self {
        let binary = std::env::var_os("UCN_MIXED_C_PEER")
            .expect("set UCN_MIXED_C_PEER to the CTest Capability executable");
        let mut command = Command::new(binary);
        command.args([
            mode,
            if c_device { "1" } else { "0" },
            &device_mtu.to_string(),
            &authority_mtu.to_string(),
        ]);
        if stall_owner {
            command.arg("owner-busy");
        }
        let mut child = command
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .spawn()
            .unwrap();
        Self {
            input: child.stdin.take().unwrap(),
            output: BufReader::new(child.stdout.take().unwrap()),
            child,
        }
    }
    fn line(&mut self) -> String {
        let mut line = String::new();
        assert_ne!(
            self.output.read_line(&mut line).unwrap(),
            0,
            "C peer exited before reporting"
        );
        line
    }
    fn step(
        &mut self,
        now: u64,
        frame: Option<&[u8]>,
        expected_rx: i32,
    ) -> (Option<ProfileSelect>, Vec<u8>) {
        self.step_allow(now, frame, &[expected_rx])
    }
    fn step_allow(
        &mut self,
        now: u64,
        frame: Option<&[u8]>,
        expected_rx: &[i32],
    ) -> (Option<ProfileSelect>, Vec<u8>) {
        let opcode = frame.as_ref().map(|f| u16::from_be_bytes([f[27], f[28]]));
        self.send(now, frame);
        let line = self.line();
        let fields: Vec<_> = line.split_whitespace().collect();
        assert_eq!(fields.len(), 5, "{line}");
        assert!(
            fields[0] == "STEP"
                && expected_rx.contains(&fields[1].parse::<i32>().unwrap())
                && fields[2] == "0",
            "t={now} input opcode={opcode:?}: {line}"
        );
        let selected =
            (fields[3] != "-").then(|| decode_profile_select(&unhex(fields[3])).unwrap());
        (selected, decode_carrier_hex(fields[4]))
    }
    fn send(&mut self, now: u64, frame: Option<&[u8]>) {
        if let Some(frame) = frame {
            let mut carrier = [0; CARRIER_MAX];
            let used = encode(frame, &mut carrier).unwrap();
            writeln!(self.input, "{now} {}", hex(&carrier[..used])).unwrap();
        } else {
            writeln!(self.input, "{now}").unwrap();
        }
        self.input.flush().unwrap();
    }
    fn finish(mut self) {
        drop(self.input);
        assert!(self.child.wait().unwrap().success());
    }
}

// Same deterministic Host-only product HMAC as native_join_fixture.c. Both
// real Security Owners independently construct AAD and verify incoming tags.
struct MixedCrypto {
    expected: HandshakeCandidate,
    evidence: Option<Evidence>,
    #[cfg(feature = "peer-reauth")]
    reauth: Option<PeerReauthRecord>,
}
impl MixedCrypto {
    const fn new(expected: HandshakeCandidate, evidence: Option<Evidence>) -> Self {
        Self {
            expected,
            evidence,
            #[cfg(feature = "peer-reauth")]
            reauth: None,
        }
    }
    fn tag<const N: usize>(kind: u8, key: KeySelector, aad: &[u8], body: &[u8]) -> [u8; N] {
        let mut bytes = vec![0x36; 64];
        bytes[..32].fill(0x36 ^ 0x42);
        bytes.extend_from_slice(&[kind, key.suite as u8]);
        bytes.extend_from_slice(&key.key_id.get().to_be_bytes());
        bytes.extend_from_slice(&key.key_generation.to_be_bytes());
        for len in if kind == 1 {
            [0, aad.len(), body.len()]
        } else {
            [aad.len(), 0, 0]
        } {
            bytes.extend_from_slice(&u16::try_from(len).unwrap().to_be_bytes());
        }
        bytes.extend_from_slice(aad);
        bytes.extend_from_slice(body);
        let inner = sha256(&bytes, &mut DigestWorkspace::new());
        bytes.resize(96, 0);
        bytes[..64].fill(0x5c);
        bytes[..32].fill(0x5c ^ 0x42);
        bytes[64..].copy_from_slice(&inner);
        sha256(&bytes, &mut DigestWorkspace::new())[..N]
            .try_into()
            .unwrap()
    }
}
impl CryptoProvider for MixedCrypto {
    fn verify_session_proof(&mut self, candidate: &HandshakeCandidate, proof: &[u8]) -> Result<()> {
        let mut expected = self.expected;
        #[cfg(feature = "peer-reauth")]
        if let Some(record) = self.reauth {
            return if *candidate == expected && mixed_join::reauth_bundle(record)? == proof {
                Ok(())
            } else {
                Err(Error::Security)
            };
        }
        let evidence = if let Some(evidence) = &self.evidence {
            if candidate.expires_at_us > expected.expires_at_us {
                return Err(Error::Security);
            }
            expected.expires_at_us = candidate.expires_at_us;
            evidence.bytes()
        } else {
            b"host provisioned peer"
        };
        if *candidate == expected && proof == evidence {
            Ok(())
        } else {
            Err(Error::Security)
        }
    }
    fn compute_origin_tag(
        &mut self,
        key: KeySelector,
        aad: &[u8],
        body: &[u8],
        out: &mut [u8; 16],
    ) -> Result<()> {
        *out = Self::tag(1, key, aad, body);
        Ok(())
    }
    fn verify_origin_tag(
        &mut self,
        key: KeySelector,
        aad: &[u8],
        body: &[u8],
        tag: &[u8; 16],
    ) -> Result<()> {
        if *tag == Self::tag(1, key, aad, body) {
            Ok(())
        } else {
            Err(Error::Security)
        }
    }
    fn compute_hop_tag(&mut self, key: KeySelector, aad: &[u8], out: &mut [u8; 12]) -> Result<()> {
        *out = Self::tag(2, key, aad, &[]);
        Ok(())
    }
    fn verify_hop_tag(&mut self, key: KeySelector, aad: &[u8], tag: &[u8; 12]) -> Result<()> {
        if *tag == Self::tag(2, key, aad, &[]) {
            Ok(())
        } else {
            Err(Error::Security)
        }
    }
    fn seal_origin(&mut self, _: SealOriginRequest<'_>) -> Result<()> {
        Err(Error::Unsupported)
    }
    fn open_origin(&mut self, _: OpenOriginRequest<'_>) -> Result<()> {
        Err(Error::Unsupported)
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum Exchange {
    Nominal,
    DropReply(u16),
    BusyOwner,
}

#[derive(Default)]
struct ReplyLoss {
    lost: Option<Vec<u8>>,
    retried: bool,
}

impl ReplyLoss {
    fn should_drop(&mut self, frame: &[u8], opcode: u16) -> bool {
        let outer = u16::from_be_bytes([frame[27], frame[28]]);
        let is_reply = outer == opcode
            || (outer == 0x108
                && u16::from_be_bytes([frame[29], frame[30]]) == opcode
                && frame[33] == 1);
        if !is_reply {
            return false;
        }
        if let Some(lost) = &self.lost {
            let origin_end = lost.len() - 16;
            assert_eq!(
                &frame[..frame.len() - 16],
                &lost[..origin_end],
                "retry must keep entire Origin frame"
            );
            assert_ne!(
                &frame[origin_end..origin_end + 4],
                &lost[origin_end..origin_end + 4],
                "retry must use new Hop sequence"
            );
            self.retried = true;
            false
        } else {
            self.lost = Some(frame.to_vec());
            true
        }
    }
}

#[allow(clippy::too_many_lines)] // Keep the actual two-peer sequence visible in one test.
fn exchange(c_device: bool, device_mtu: u16, authority_mtu: u16, scenario: Exchange) {
    let drop_reply = if let Exchange::DropReply(opcode) = scenario {
        Some(opcode)
    } else {
        None
    };
    let mut c = CPeer::spawn(
        c_device,
        device_mtu,
        authority_mtu,
        scenario == Exchange::BusyOwner,
    );
    let prologue = c.line();
    let mut seed = prologue.split_whitespace();
    assert_eq!(seed.next(), Some("SESSION"));
    let start = seed.next().unwrap().parse::<u64>().unwrap() + 10;
    let (realm, width, candidate) = decode_session_record(&unhex(seed.next().unwrap())).unwrap();
    let mtu = if c_device { authority_mtu } else { device_mtu };
    let generation = candidate.link_generation.get();
    let role = if c_device {
        CapabilityRole::Responder
    } else {
        CapabilityRole::Initiator
    };
    let gate = CallbackGate::new(45).unwrap();
    let domain = [SessionDomainRule {
        domain: SESSION,
        peer_principal: candidate.peer.principal,
    }];
    let service = ServiceId::new(1).unwrap();
    let rules: Vec<_> = (0x101..=0x108)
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
        .collect();
    let mut security = SecurityOwner::<2, 8>::new(SecurityConfig {
        runtime_instance: 1,
        owner_instance: 8,
        persistence_business_owner_instance: 22,
        persistence_owner_instance: 3,
        realm,
        address_width: width,
        provider_gate: &gate,
        session_domains: &domain,
        replay_reservation_lifetime_us: 2000,
        acl: &rules,
    })
    .unwrap();
    let mut crypto = MixedCrypto::new(candidate, None);
    let mut facts = CurrentFacts {
        local: candidate.local,
        peer: candidate.peer,
        link_generation: candidate.link_generation,
        policy_generation: candidate.policy_generation,
        now_us: start - 2,
    };
    let session = media_session(&mut security, &mut crypto, candidate, facts);
    let ingress = Ingress::<FRAME>::new(44).unwrap();
    let mut adapter = Adapter::<FRAME>::new(44, &ingress).unwrap();
    let link = adapter.open_link(0, generation, usize::from(mtu)).unwrap();
    adapter.try_set_rx_enabled(true).unwrap();
    facts.now_us = start;
    let mut peer = JournalPeer {
        session,
        facts,
        link,
        fingerprint: candidate.origin_fingerprint,
    };
    let mut requirements = capability_join::requirements();
    requirements.minimum_message_class = MessageClass::T32;
    let mut runtime = CapabilityRuntime::<FRAME>::new(
        42,
        role,
        peer,
        &security,
        &adapter,
        capability_join::record(generation, u32::from(mtu)),
        requirements,
        service,
        100_000,
        1000,
        64,
        100_000,
        100_000,
    )
    .unwrap();
    if !c_device {
        runtime.start(peer, &security, &adapter).unwrap();
    }
    let mut driver = Driver::new(DriverSubmit::Complete(TerminalOutcome::Success));
    let mut counter = Counter(1);
    let mut hop = Hop(1);
    let mut work = SecurityPacketWorkspace::<192>::new();
    let mut rust_advertise = [0; 2]; // direct, fragmented
    let mut rust_ack = [0; 2];
    let mut last_rust_frame = None;
    let mut rejected_bad_tag = [false; 2]; // Advertise, Ack
    let mut loss = ReplyLoss::default();
    for tick in 0..1500 {
        peer.facts.now_us = start + tick * 10;
        runtime.retire(&mut adapter, &mut driver, 5).unwrap();
        let rust_frame = driver.frames.pop();
        assert!(driver.frames.is_empty());
        driver.tokens.clear();
        let mut forward = rust_frame.as_deref();
        if let Some(f) = &rust_frame {
            let op = u16::from_be_bytes([f[27], f[28]]);
            let (inner, kind) = if op == 0x108 {
                (u16::from_be_bytes([f[29], f[30]]), 1)
            } else {
                (op, 0)
            };
            match inner {
                0x103 => rust_advertise[kind] += 1,
                0x105 => rust_ack[kind] += 1,
                _ => {}
            }
            if c_device && drop_reply.is_some_and(|opcode| loss.should_drop(f, opcode)) {
                forward = None;
            }
            if scenario == Exchange::Nominal && kind == 0 && matches!(op, 0x103 | 0x105) {
                let rejected = &mut rejected_bad_tag[usize::from(op == 0x105)];
                if !*rejected {
                    let mut invalid = f.clone();
                    *invalid.last_mut().unwrap() ^= 1;
                    let (profile, output) = c.step(peer.facts.now_us, Some(&invalid), -5);
                    assert_eq!(profile, None);
                    assert!(output.is_empty());
                    *rejected = true;
                }
            }
            if forward.is_some() {
                last_rust_frame = Some(f.clone());
            }
        }
        let (cs, frame) = if scenario == Exchange::Nominal {
            c.step(peer.facts.now_us, forward, 0)
        } else {
            // A late HELLO/QUERY can leave its original receive phase. Other
            // unsupported frames must still fail the test.
            let allowed: &[i32] = if forward.is_some_and(|f| matches!(f[27..29], [1, 1 | 7])) {
                &[0, -8, -6, -14]
            } else {
                &[0, -8, -6]
            };
            c.step_allow(peer.facts.now_us, forward, allowed)
        };
        if !frame.is_empty()
            && (c_device || !drop_reply.is_some_and(|opcode| loss.should_drop(&frame, opcode)))
        {
            publish(&ingress, link, &frame, peer.facts.now_us, 77);
            let result = runtime.receive(peer, &mut security, &mut crypto, &mut adapter, &mut work);
            if scenario == Exchange::Nominal || !matches!(result, Err(Error::Replay | Error::State))
            {
                result.unwrap_or_else(|err| {
                    panic!(
                        "Rust RX failed t={} op={:02x?}: {err:?}",
                        peer.facts.now_us,
                        &frame[27..29]
                    )
                });
            }
        }
        if let (Some(cs), Ok(rs)) = (cs, runtime.selected(peer, &security, &adapter)) {
            if frame.is_empty() && adapter.tx_is_quiescent() {
                assert_eq!(cs, if c_device { rs.reverse() } else { rs });
                if scenario != Exchange::Nominal {
                    if scenario == Exchange::BusyOwner {
                        assert!(rust_advertise[0] > 0);
                    } else {
                        assert!(loss.lost.is_some() && loss.retried);
                    }
                    c.finish();
                    return;
                }
                let mtu = device_mtu.min(authority_mtu);
                assert_eq!(
                    rust_advertise,
                    if c_device && mtu >= 129 {
                        [1, 0]
                    } else {
                        [0, 2]
                    }
                );
                assert_eq!(
                    rust_ack,
                    if !c_device {
                        [0, 0]
                    } else if mtu >= 136 {
                        [1, 0]
                    } else {
                        [0, 2]
                    }
                );
                assert_eq!(
                    rejected_bad_tag,
                    [c_device && mtu >= 129, c_device && mtu >= 136]
                );
                let (profile, output) =
                    c.step(peer.facts.now_us + 1, last_rust_frame.as_deref(), -6);
                assert_eq!(profile, Some(cs));
                assert!(output.is_empty());
                c.finish();
                return;
            }
        }
        runtime
            .drive_with_hop(
                peer,
                &mut security,
                &mut crypto,
                &mut counter,
                Some(&mut hop),
                &mut adapter,
                &mut driver,
                &mut work,
            )
            .unwrap();
    }
    panic!("mixed exchange did not converge: {c_device} {device_mtu}/{authority_mtu}");
}

fn media_session(
    security: &mut SecurityOwner<'_, 2, 8>,
    crypto: &mut MixedCrypto,
    candidate: HandshakeCandidate,
    facts: CurrentFacts,
) -> SessionHandle {
    let mut session = None;
    media(|media, flash| {
        let (handle, requirement) = security
            .prepare_static_session(
                crypto,
                candidate,
                HandshakeProof {
                    bytes: b"host provisioned peer",
                },
                sbase(media),
                facts,
            )
            .unwrap();
        let request = media
            .submit(&requirement.persistence_request(), facts.now_us)
            .unwrap();
        security.bind_persistence(handle, request).unwrap();
        drive_media(media, flash, facts.now_us + 1);
        security
            .activate(
                handle,
                request,
                media.proof_get(request).unwrap(),
                CurrentFacts {
                    now_us: facts.now_us + 1,
                    ..facts
                },
            )
            .unwrap();
        media.proof_retire(request).unwrap();
        session = Some(handle);
    });
    session.unwrap()
}

struct Counter(u64);
impl C0TransactionOwner for Counter {
    fn preview(&self) -> Result<C0TransactionId> {
        C0TransactionId::new(self.0)
    }
    fn burn(&mut self, v: C0TransactionId) -> Result<()> {
        assert_eq!(self.0, v.get());
        self.0 += 1;
        Ok(())
    }
}
struct Hop(u32);
impl HopSequenceOwner for Hop {
    fn preview(&self) -> Result<HopSequence> {
        HopSequence::new(self.0)
    }
    fn burn(&mut self, v: HopSequence) -> Result<()> {
        assert_eq!(self.0, v.get());
        self.0 += 1;
        Ok(())
    }
}

#[test]
#[ignore = "requires separately built UCN_MIXED_C_PEER Host executable"]
fn mixed_capability_both_roles_and_mtu() {
    for c_device in [true, false] {
        for (device, authority) in [
            (127, 128),
            (127, 136),
            (136, 127),
            (129, 135),
            (136, 136),
            (160, 160),
        ] {
            exchange(c_device, device, authority, Exchange::Nominal);
        }
    }
}

#[test]
#[ignore = "requires separately built UCN_MIXED_C_PEER Host executable"]
fn mixed_capability_lost_reply_preserves_origin_with_fresh_hop() {
    for c_device in [true, false] {
        for mtu in [127, 160] {
            for opcode in [0x103, 0x105] {
                exchange(c_device, mtu, mtu, Exchange::DropReply(opcode));
            }
        }
    }
}

#[test]
#[ignore = "requires separately built UCN_MIXED_C_PEER Host executable"]
fn mixed_capability_publishes_single_record_after_c_owner_recovers() {
    exchange(true, 160, 160, Exchange::BusyOwner);
}
