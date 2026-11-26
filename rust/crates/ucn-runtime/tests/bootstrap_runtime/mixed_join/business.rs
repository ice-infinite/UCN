//! Real C1/H1/O1 delivery on an established JOIN or successor Session.
use super::*;

struct Origin(u32);
impl OriginSequenceOwner for Origin {
    fn preview(&self) -> Result<OriginSequence> {
        OriginSequence::new(self.0)
    }
    fn burn(&mut self, sequence: OriginSequence) -> Result<()> {
        assert_eq!(sequence.get(), self.0);
        self.0 = self.0.checked_add(1).ok_or(Error::Exhausted)?;
        Ok(())
    }
}

fn biz_step(
    c: &mut CPeer,
    now: u64,
    outgoing: Option<&[u8]>,
    status: &str,
    payload: &[u8],
) -> Vec<u8> {
    c.send(now, outgoing);
    let row = c.line();
    let fields: Vec<_> = row.split_whitespace().collect();
    assert_eq!(fields.len(), 4, "{row}");
    assert_eq!(fields[..2], ["BIZ", status], "{row}");
    assert_eq!(unhex(fields[2]), payload);
    decode_carrier_hex(fields[3])
}

fn biz_identity(source: Binding, dest: Binding, seq: OriginSequence) -> [u8; 46] {
    let mut bytes = [0; 46];
    bytes[..16].copy_from_slice(&source.principal);
    bytes[16..20].copy_from_slice(&source.generation.get().to_be_bytes());
    bytes[20..36].copy_from_slice(&dest.principal);
    bytes[36..40].copy_from_slice(&dest.generation.get().to_be_bytes());
    bytes[40..42].copy_from_slice(&1_u16.to_be_bytes());
    bytes[42..].copy_from_slice(&seq.get().to_be_bytes());
    bytes
}

fn biz_access(peer: JournalPeer, direction: AccessDirection) -> AccessRequest {
    AccessRequest {
        session: peer.session,
        context_fingerprint: peer.fingerprint,
        service: ServiceId::new(1).unwrap(),
        protocol_opcode: 0,
        direction,
    }
}

fn biz_receive(
    ingress: &Ingress<FRAME>,
    adapter: &mut Adapter<'_, FRAME>,
    security: &mut SecurityOwner<'_, 2, 8>,
    crypto: &mut MixedCrypto,
    peer: JournalPeer,
    frame: &[u8],
) -> Result<[u8; 4]> {
    publish(ingress, peer.link, frame, peer.facts.now_us, 77);
    let mut raw = [0; FRAME];
    let rx = adapter.rx_claim(&mut raw)?;
    adapter.rx_retire(rx.token)?;
    assert_eq!(rx.link, peer.link);
    assert_eq!(rx.meta.sender_discriminator, 77);
    let packet = &raw[..rx.frame_bytes];
    let header = ucn_wire::CommonHeader::decode(packet)?;
    assert_eq!(header.contract, HeaderContract::C1);
    assert_eq!(header.traffic_class, TrafficClass::Q1);
    let seq = OriginSequence::new(u32::from_be_bytes(packet[9..13].try_into().unwrap()))?;
    let mut plain = [0; 4];
    let open = security.open_packet(
        crypto,
        peer.session,
        peer.facts,
        biz_access(peer, AccessDirection::Inbound),
        OpenPacketPlan {
            packet,
            prefix_bytes: 13,
            canonical_identity: &biz_identity(peer.facts.peer, peer.facts.local, seq),
            origin_context: OriginContext::Sequenced {
                contract: HeaderContract::C1,
                fingerprint: peer.fingerprint,
                sequence: seq,
            },
            hop_profile: HopProfile::H1,
        },
        &mut SecurityPacketWorkspace::<192>::new(),
        &mut plain,
    )?;
    if open.disposition != OpenDisposition::FreshAuthenticated {
        security.replay_abort(open.replay)?;
        return Err(Error::Replay);
    }
    security.replay_commit(open.replay, peer.facts)?;
    assert_eq!(open.payload_bytes, 4);
    Ok(plain)
}

#[allow(clippy::too_many_arguments)] // The handoff borrows the same Owners and counters.
pub(super) fn bidirectional(
    c: &mut CPeer,
    ingress: &Ingress<FRAME>,
    adapter: &mut Adapter<'_, FRAME>,
    driver: &mut Driver,
    security: &mut SecurityOwner<'_, 2, 8>,
    crypto: &mut MixedCrypto,
    hop: &mut Hop,
    mut peer: JournalPeer,
    predecessor: Option<&[Vec<u8>; 2]>,
) -> [Vec<u8>; 2] {
    let now = peer.facts.now_us;
    writeln!(c.input, "B {now}").unwrap();
    c.input.flush().unwrap();
    assert_eq!(c.line().trim(), "BUSINESS");
    peer.facts.now_us += 1;
    let from_c = if let Some([old_c, old_rust]) = predecessor {
        assert_eq!(
            biz_receive(ingress, adapter, security, crypto, peer, old_c),
            Err(Error::Security)
        );
        biz_step(c, now + 1, Some(old_rust), "-5", &[])
    } else {
        biz_step(c, now + 1, None, "0", &[])
    };
    assert_eq!(from_c.len(), 49);
    let mut corrupt = from_c.clone();
    *corrupt.last_mut().unwrap() ^= 1;
    assert_eq!(
        biz_receive(ingress, adapter, security, crypto, peer, &corrupt),
        Err(Error::Security)
    );
    assert_eq!(
        biz_receive(ingress, adapter, security, crypto, peer, &from_c),
        Ok(*b"c->r")
    );
    assert_eq!(
        biz_receive(ingress, adapter, security, crypto, peer, &from_c),
        Err(Error::Replay)
    );

    let mut seq = Origin(1);
    let sequence = seq.preview().unwrap();
    let mut prefix = [0; 13];
    ucn_wire::CommonHeader {
        contract: HeaderContract::C1,
        traffic_class: TrafficClass::Q1,
        delivery: DeliveryGuarantee::BestEffort,
        interaction: InteractionRole::OneWay,
        payload_kind: PayloadKind::Data,
        origin_security: OriginSecurity::O1,
        hop_limit: HopLimit::new(1).unwrap(),
    }
    .encode(&mut prefix);
    prefix[3..5].copy_from_slice(
        &u16::try_from(peer.facts.local.address.get())
            .unwrap()
            .to_be_bytes(),
    );
    prefix[5..7].copy_from_slice(
        &u16::try_from(peer.facts.peer.address.get())
            .unwrap()
            .to_be_bytes(),
    );
    prefix[7..9].copy_from_slice(&1_u16.to_be_bytes());
    prefix[9..13].copy_from_slice(&sequence.get().to_be_bytes());
    let mut frame = [0; FRAME];
    let bytes = security
        .protect_packet(
            crypto,
            OriginCounterOwner::Sequence(&mut seq),
            peer.session,
            peer.facts,
            biz_access(peer, AccessDirection::Outbound),
            PacketPlan {
                prefix: &prefix,
                payload: b"r->c",
                canonical_identity: &biz_identity(peer.facts.local, peer.facts.peer, sequence),
                origin_context: OriginContext::Sequenced {
                    contract: HeaderContract::C1,
                    fingerprint: peer.fingerprint,
                    sequence,
                },
                hop_profile: HopProfile::H1,
            },
            Some(hop),
            &mut SecurityPacketWorkspace::<192>::new(),
            &mut frame,
        )
        .unwrap();
    assert_eq!(bytes, 49);
    let token = adapter.tx_reserve(peer.link, 0).unwrap();
    let view = adapter.tx_submit(token, &frame[..bytes], driver).unwrap();
    assert_eq!(view.terminal, Some(TerminalOutcome::Success));
    adapter.tx_retire(token).unwrap();
    let from_rust = driver.frames.pop().unwrap();
    let mut corrupt = from_rust.clone();
    *corrupt.last_mut().unwrap() ^= 1;
    assert!(biz_step(c, now + 2, Some(&corrupt), "-5", &[]).is_empty());
    assert!(biz_step(c, now + 3, Some(&from_rust), "0", b"r->c").is_empty());
    assert!(biz_step(c, now + 4, Some(&from_rust), "-6", &[]).is_empty());
    [from_c, from_rust]
}
