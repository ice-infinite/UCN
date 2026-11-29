//! Independent wire vectors and strict structural negatives for routed Origin Reauth.
use ucn_security::{
    Binding, ORIGIN_REAUTH_RECOVERY_SIGN_BYTES, OriginReauthFragment, OriginReauthRecord,
    OriginReauthRecoveryRecord, decode_origin_reauth_fragment,
    decode_origin_reauth_recovery_fragment, encode_origin_reauth_fragment,
    encode_origin_reauth_recovery_fragment,
};
use ucn_types::{AddressWidth, BindingGeneration, Error, NodeAddress, RealmId, ServiceId};

#[test]
fn cold_evidence_exact_record_and_single_consumption() {
    use ucn_security::OriginColdEvidence;
    let mut raw = [0u8; 368];
    raw[..8].copy_from_slice(b"ORC1\x01\x01\x10\x00");
    for offset in [8, 16, 24] {
        raw[offset + 7] = 2;
    }
    raw[32..48].fill(0x11);
    raw[48..64].fill(0x22);
    raw[64..80].fill(0x33);
    raw[83] = 7;
    raw[96..240].copy_from_slice(&golden());
    raw[240..256].fill(0x44);
    raw[304..320].fill(0x55);
    let initial = OriginColdEvidence::decode(&raw).unwrap();
    assert_eq!(initial.as_bytes(), &raw);
    assert_eq!(initial.response().unwrap(), record());
    assert_eq!(initial.hello_proof(), &[0x44; 16]);
    assert_eq!(initial.challenge_proof(), &[0x55; 16]);
    assert_eq!(initial.consumed_transaction(), None);
    let newer = record().transaction + 1;
    assert_eq!(
        initial.clone().consume(record().transaction).err(),
        Some(Error::Replay)
    );
    let used = initial.consume(newer).unwrap();
    assert_eq!(used.consumed_transaction(), Some(newer));
    assert_eq!(used.clone().consume(newer + 1).err(), Some(Error::Replay));
    assert_eq!(
        OriginColdEvidence::decode(used.as_bytes())
            .unwrap()
            .as_bytes(),
        used.as_bytes()
    );
    for offset in [7, 84, 88, 256, 320] {
        let mut malformed = raw;
        malformed[offset] = 1;
        assert!(
            OriginColdEvidence::decode(&malformed).is_err(),
            "offset {offset}"
        );
    }
    let mut malformed = raw;
    malformed[97] = 1; // Challenge must not be frozen as the V1 Response.
    assert!(OriginColdEvidence::decode(&malformed).is_err());
}

#[test]
fn cold_foundation_record_matches_independent_common_golden() {
    use ucn_security::{OriginColdEvidence, OriginColdEvidenceBinding};
    let response = common_v1_response();
    let evidence = OriginColdEvidence::prepared(
        OriginColdEvidenceBinding {
            session_domain_id: 0x8001,
            record_generation: 2,
            foundation_transaction: 11,
            session_body_digest: core::array::from_fn(|i| 0x50 + u8::try_from(i).unwrap()),
            previous_body_digest: core::array::from_fn(|i| 0x60 + u8::try_from(i).unwrap()),
            authority_principal: core::array::from_fn(|i| 0x90 + u8::try_from(i).unwrap()),
            authority_generation: 7,
        },
        response,
        &(1..17).collect::<Vec<u8>>(),
        &(17..33).collect::<Vec<u8>>(),
    )
    .unwrap();
    let sha = |value: &OriginColdEvidence| {
        ucn_digest::sha256(value.as_bytes(), &mut ucn_digest::DigestWorkspace::new())
    };
    assert_eq!(
        sha(&evidence).as_slice(),
        decode_hex("84F50B102E7A418E805E503BB44B8EB223C68475F9873FAD727F5BDE36546FCA"),
    );
    assert_eq!(
        sha(&evidence.consume(response.transaction + 1).unwrap()).as_slice(),
        decode_hex("8E493A66F3895CA5C666AFC42A3CA5AE6C98CD30F903D2A13B0A9C50191AD961"),
    );
}

fn decode_hex(input: &str) -> Vec<u8> {
    input
        .as_bytes()
        .chunks_exact(2)
        .map(|v| u8::from_str_radix(std::str::from_utf8(v).unwrap(), 16).unwrap())
        .collect()
}

fn common_v1_response() -> OriginReauthRecord {
    OriginReauthRecord::decode(&decode_hex(concat!(
        "01020201010203043041500050010000",
        "0000123400000101101112131415161718191A1B1C1D1E1F",
        "0000567800000202202122232425262728292A2B2C2D2E2F",
        "000000070000000DA0A1A2A3A4A5A6A7A8A9AAABACADAEAFB0B1B2B3B4B5B6B7B8B9BABBBCBDBEBF",
        "000000080000000E01020304050607081112131415161718212223242526272800000000000F4240",
    )))
    .unwrap()
}

const GOLDEN: &str = concat!(
    "01020201102030401234012304560000", // envelope, exact Service and ordered keys
    "000001020102030444444444444444444444444444444444", // initiator
    "000003040506070888888888888888888888888888888888", // responder
    "1122334455667788",                 // durable generations
    "2323232323232323232323232323232323232323232323232323232323232323", // durable digest
    "1122334555667789",                 // successors
    "010203040506070811121314151617182122232425262728", // transaction, two nonces
    "0000000000001388",                 // maximum duration
);

fn golden() -> Vec<u8> {
    GOLDEN
        .as_bytes()
        .chunks_exact(2)
        .map(|v| u8::from_str_radix(std::str::from_utf8(v).unwrap(), 16).unwrap())
        .collect()
}

#[test]
fn recovery_v2_canonical_shape_signing_domain_and_fragment_are_not_v1() {
    let r = OriginReauthRecoveryRecord {
        record: record(),
        responder_session: 0x1122_3343,
        responder_origin_key_generation: 0x5566_7787,
        responder_transcript_digest: [0x6b; 32],
    };
    let mut expect = golden();
    expect[0] = 2;
    expect.extend_from_slice(&[0x11, 0x22, 0x33, 0x43, 0x55, 0x66, 0x77, 0x87]);
    expect.extend_from_slice(&[0x6b; 32]);
    let mut bytes = [0xcc; 184];
    r.encode(&mut bytes).unwrap();
    assert_eq!(bytes.as_slice(), expect);
    assert_eq!(OriginReauthRecoveryRecord::decode(&bytes), Ok(r));
    assert_eq!(
        OriginReauthRecord::decode(&bytes[..144]),
        Err(Error::Malformed)
    );
    assert_eq!(
        OriginReauthRecoveryRecord::decode(&bytes[..183]),
        Err(Error::Malformed)
    );
    let mut other_version = bytes;
    other_version[0] = 1;
    assert_eq!(
        OriginReauthRecoveryRecord::decode(&other_version),
        Err(Error::Malformed)
    );
    let mut message = [0xcc; ORIGIN_REAUTH_RECOVERY_SIGN_BYTES];
    r.signing_message(&mut message).unwrap();
    assert_eq!(&message[..21], b"UCN6-ORIGIN-REAUTH-V2");
    assert_eq!(&message[21..], &bytes);
    for invalid in [
        OriginReauthRecoveryRecord {
            responder_session: r.record.previous_session,
            ..r
        },
        OriginReauthRecoveryRecord {
            responder_origin_key_generation: r.responder_origin_key_generation - 1,
            ..r
        },
        OriginReauthRecoveryRecord {
            responder_transcript_digest: [0; 32],
            ..r
        },
    ] {
        let mut out = [0xcc; 184];
        assert!(invalid.encode(&mut out).is_err());
        assert_eq!(out, [0xcc; 184]);
    }
    let mut hello = OriginReauthRecoveryRecord {
        record: OriginReauthRecord {
            stage: 0,
            responder_nonce: 0,
            ..r.record
        },
        ..r
    };
    assert_eq!(hello.validate(), Err(Error::Malformed));
    hello.responder_session = 0;
    hello.responder_origin_key_generation = 0;
    hello.responder_transcript_digest = [0; 32];
    assert_eq!(hello.validate(), Ok(()));
    let f = OriginReauthFragment {
        stage: 2,
        index: 3,
        total_bytes: 249,
        transaction: 9,
        data: &[0xc3; 57],
    };
    let mut out = [0xcc; 82];
    assert_eq!(
        encode_origin_reauth_fragment(f, &mut out),
        Err(Error::Malformed)
    );
    assert_eq!(out, [0xcc; 82]);
    let size = encode_origin_reauth_recovery_fragment(f, &mut out).unwrap();
    assert_eq!(size, 75);
    assert_eq!(&out[..10], &[1, 2, 3, 4, 0, 249, 0, 192, 64, 0]);
    assert_eq!(decode_origin_reauth_recovery_fragment(&out[..size]), Ok(f));
    assert_eq!(
        decode_origin_reauth_fragment(&out[..size]),
        Err(Error::Malformed)
    );
}

#[test]
fn common_recovery_response_matches_independent_signed_digest() {
    fn bytes(s: &str) -> Vec<u8> {
        s.as_bytes()
            .chunks_exact(2)
            .map(|v| u8::from_str_radix(std::str::from_utf8(v).unwrap(), 16).unwrap())
            .collect()
    }
    let raw = bytes(concat!(
        "02020201010203043041500050010000",
        "0000123400000101101112131415161718191A1B1C1D1E1F",
        "0000567800000202202122232425262728292A2B2C2D2E2F",
        "000000080000000E3470E686A2A21BD8AE3D703754F434150D63A7A5FC7F3DC5F73A2121622FC577",
        "000000090000000F01020304050607091112131415161719212223242526272900000000000F4240",
        "000000070000000DA0A1A2A3A4A5A6A7A8A9AAABACADAEAFB0B1B2B3B4B5B6B7B8B9BABBBCBDBEBF",
    ));
    let mut buffer = [0; ORIGIN_REAUTH_RECOVERY_SIGN_BYTES];
    let record = OriginReauthRecoveryRecord::decode(&raw).unwrap();
    record.signing_message(&mut buffer).unwrap();
    assert_eq!(
        ucn_digest::sha256(&buffer, &mut ucn_digest::DigestWorkspace::new()).as_slice(),
        bytes("22CB52DF9075C49EFEA5B3D55795F7114BAD00FC58F2F05B2DC82586E6FC899F"),
    );
    assert_eq!(&buffer[21..], raw);
}

fn record() -> OriginReauthRecord {
    let bind = |address, generation, digest| Binding {
        address: NodeAddress::new(address, AddressWidth::A1).unwrap(),
        generation: BindingGeneration::active(generation).unwrap(),
        principal: [digest; 16],
    };
    OriginReauthRecord {
        stage: 2,
        width: AddressWidth::A1,
        origin_suite: 1,
        realm: RealmId::new(0x1020_3040).unwrap(),
        service: ServiceId::new(0x1234).unwrap(),
        origin_keys: [0x0123, 0x0456],
        initiator: bind(0x0102, 0x0102_0304, 0x44),
        responder: bind(0x0304, 0x0506_0708, 0x88),
        previous_session: 0x1122_3344,
        previous_origin_key_generation: 0x5566_7788,
        previous_transcript_digest: [0x23; 32],
        next_session: 0x1122_3345,
        next_origin_key_generation: 0x5566_7789,
        transaction: 0x0102_0304_0506_0708,
        initiator_nonce: 0x1112_1314_1516_1718,
        responder_nonce: 0x2122_2324_2526_2728,
        session_max_duration_us: 5000,
    }
}

#[test]
fn independently_spelled_record144_matches_and_decodes() {
    let expected = golden();
    let mut out = [0xcc; 144];
    record().encode(&mut out).unwrap();
    assert_eq!(out.as_slice(), expected);
    assert_eq!(OriginReauthRecord::decode(&expected), Ok(record()));
    let mut with_tail = expected.clone();
    with_tail.push(0);
    assert_eq!(
        OriginReauthRecord::decode(&with_tail),
        Err(Error::Malformed)
    );
    assert_eq!(
        OriginReauthRecord::decode(&expected[..143]),
        Err(Error::Malformed)
    );
}

#[test]
fn strict_generations_freshness_reserved_and_zero_writes() {
    let base = record();
    let invalid = [
        OriginReauthRecord { stage: 0, ..base },
        OriginReauthRecord {
            responder_nonce: 0,
            ..base
        },
        OriginReauthRecord {
            initiator_nonce: 0,
            ..base
        },
        OriginReauthRecord {
            origin_keys: [1, 1],
            ..base
        },
        OriginReauthRecord {
            origin_keys: [1, u16::MAX],
            ..base
        },
        OriginReauthRecord {
            previous_transcript_digest: [0; 32],
            ..base
        },
        OriginReauthRecord {
            previous_session: u32::MAX,
            next_session: 0,
            ..base
        },
        OriginReauthRecord {
            next_session: base.previous_session,
            ..base
        },
        OriginReauthRecord {
            next_origin_key_generation: base.previous_origin_key_generation + 2,
            ..base
        },
        OriginReauthRecord {
            origin_suite: 0,
            ..base
        },
        OriginReauthRecord {
            session_max_duration_us: (i64::MAX as u64) + 1,
            ..base
        },
    ];
    for bad in invalid {
        let mut out = [0xcc; 144];
        assert!(bad.encode(&mut out).is_err(), "accepted {bad:?}");
        assert_eq!(out, [0xcc; 144]);
    }
    let mut raw = golden();
    for i in [14, 15] {
        raw[i] = 1;
        assert_eq!(OriginReauthRecord::decode(&raw), Err(Error::Malformed));
        raw[i] = 0;
    }
    assert!(
        OriginReauthRecord {
            stage: 0,
            responder_nonce: 0,
            previous_session: u32::MAX - 1,
            next_session: u32::MAX,
            ..base
        }
        .validate()
        .is_ok()
    );
}

#[test]
fn fragment_exact_geometry_and_output_failure() {
    let data = [0xab; 17];
    let f = OriginReauthFragment {
        stage: 3,
        index: 3,
        total_bytes: 209,
        transaction: 0x0102_0304_0506_0708,
        data: &data,
    };
    let mut out = [0xcc; 82];
    assert_eq!(
        encode_origin_reauth_fragment(f, &mut out[..34]),
        Err(Error::NoSpace)
    );
    assert_eq!(out, [0xcc; 82]);
    let n = encode_origin_reauth_fragment(f, &mut out).unwrap();
    assert_eq!(n, 35);
    assert_eq!(
        &out[..18],
        &[1, 3, 3, 4, 0, 209, 0, 192, 64, 0, 1, 2, 3, 4, 5, 6, 7, 8]
    );
    assert_eq!(decode_origin_reauth_fragment(&out[..n]), Ok(f));
    for i in [0, 1, 2, 3, 4, 6, 7, 8, 9] {
        let mut bad = out;
        bad[i] = 0xff;
        assert_eq!(
            decode_origin_reauth_fragment(&bad[..n]),
            Err(Error::Malformed)
        );
    }
    assert_eq!(
        decode_origin_reauth_fragment(&out[..=n]),
        Err(Error::Malformed)
    );
}

#[test]
fn shared_response_signed_digest_and_final_fragment() {
    fn parse(s: &str) -> Vec<u8> {
        s.as_bytes()
            .chunks_exact(2)
            .map(|v| u8::from_str_radix(std::str::from_utf8(v).unwrap(), 16).unwrap())
            .collect()
    }
    let canonical = parse(concat!(
        "01020201010203043041500050010000",
        "0000123400000101101112131415161718191A1B1C1D1E1F",
        "0000567800000202202122232425262728292A2B2C2D2E2F",
        "000000070000000D",
        "A0A1A2A3A4A5A6A7A8A9AAABACADAEAFB0B1B2B3B4B5B6B7B8B9BABBBCBDBEBF",
        "000000080000000E01020304050607081112131415161718212223242526272800000000000F4240",
    ));
    let r = OriginReauthRecord::decode(&canonical).unwrap();
    let mut signing_message = [0; ucn_security::ORIGIN_REAUTH_SIGN_BYTES];
    r.signing_message(&mut signing_message).unwrap();
    let expected = parse("3470E686A2A21BD8AE3D703754F434150D63A7A5FC7F3DC5F73A2121622FC577");
    assert_eq!(
        ucn_digest::sha256(&signing_message, &mut ucn_digest::DigestWorkspace::new()).as_slice(),
        expected
    );
    let body = parse("00190102030400D100C040000102030405060708303132333435363738393A3B3C3D3E3F40");
    let f = decode_origin_reauth_fragment(&body[2..]).unwrap();
    assert_eq!(
        (f.stage, f.index, f.transaction),
        (r.stage, 3, r.transaction)
    );
    let mut out = [0; 82];
    let n = encode_origin_reauth_fragment(f, &mut out).unwrap();
    assert_eq!(&out[..n], &body[2..]);
}
