#!/usr/bin/env python3
"""Independent byte oracle for the optional routed Origin Reauth candidate."""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import struct


ROOT = Path(__file__).resolve().parents[2]
CONTRACT = ROOT / 'protocol/contracts/v6-origin-reauth-v1.candidate.json'
RECOVERY = ROOT / 'protocol/contracts/v6-origin-reauth-recovery-v2.candidate.json'
COLD = ROOT / 'protocol/contracts/v6-origin-reauth-cold-v1.candidate.json'


def check_cold(response: bytes) -> None:
    contract = json.loads(COLD.read_text(encoding='utf-8'))
    golden = contract['golden']
    prepared = (
        struct.pack('>4s4B3Q16s16s16sIIQ', b'ORC1', 1, 1, 16, 0, 0x8001, 2, 11,
                    bytes(range(0x50, 0x60)), bytes(range(0x60, 0x70)),
                    bytes(range(0x90, 0xA0)), 7, 0, 0)
        + response
        + bytes(range(1, 17)).ljust(64, b'\x00')
        + bytes(range(17, 33)).ljust(64, b'\x00')
    )
    if len(prepared) != contract['body_bytes'] or prepared[:96] != bytes.fromhex(golden['prepared_header_hex']):
        raise SystemExit('cold evidence header/layout mismatch')
    if hashlib.sha256(prepared).hexdigest().upper() != golden['prepared_sha256']:
        raise SystemExit('cold PREPARED golden bytes differ')
    used = bytearray(prepared)
    used[5] = 2
    struct.pack_into('>Q', used, 88, int(golden['consumed_transaction_hex'], 16))
    if hashlib.sha256(used).hexdigest().upper() != golden['consumed_sha256']:
        raise SystemExit('cold CONSUMED golden bytes differ')
    if (contract['domain_kind'], contract['schema_id'], contract['schema_version'],
            contract['ordinary_data_header_added_bytes'], contract['session_record_added_bytes']) != (8, 0x0608, 1, 0, 0):
        raise SystemExit('cold evidence domain/schema or layer boundary changed')


def check_recovery(prior_response: bytes, prior_digest: str) -> None:
    contract = json.loads(RECOVERY.read_text(encoding='utf-8'))
    f = contract['response_golden']
    record = bytearray(prior_response)
    record[0] = 2
    record[64:104] = struct.pack('>II32s', f['previous_session'], f['previous_key_generation'],
                                bytes.fromhex(prior_digest))
    record[104:136] = struct.pack('>IIQQQ', f['next_session'], f['next_key_generation'],
                                 *(int(f[k], 16) for k in ('transaction_hex', 'initiator_nonce_hex',
                                                           'responder_nonce_hex')))
    record += prior_response[64:104]
    if len(record) != contract['record_bytes'] or record != bytes.fromhex(f['record_hex']):
        raise SystemExit('Record184 differs from both independent V1-derived histories')
    signature_input = contract['signature_domain'].encode('ascii') + record
    if hashlib.sha256(signature_input).hexdigest().upper() != f['signed_input_sha256']:
        raise SystemExit('Recovery signature-domain digest mismatch')
    for proof_len in (16, 64):
        logical = record + bytes([proof_len]) + bytes(range(1, proof_len + 1))
        for label, index in [('first', 0), ('last', 3)]:
            header = struct.pack('>HBBBBHHBBQ', 25, 1, 2, index, 4, len(logical), 64 * index, 64,
                                 0, int(f['transaction_hex'], 16))
            if header + logical[64 * index:64 * (index + 1)] != bytes.fromhex(
                f[f'fragment_{label}_proof{proof_len}_hex']
            ):
                raise SystemExit(f'Recovery {label} fragment with {proof_len}-byte proof differs')
    if contract['ordinary_data_header_added_bytes'] != 0:
        raise SystemExit('Recovery ordinary header must be unchanged')


def check_peer_restart_wake() -> None:
    with (ROOT / 'protocol/contracts/v6-shared-v1.json').open(encoding='utf-8') as source:
        contract = json.load(source)['peer_restart_wake']
    vector = contract['golden']
    nonce = 0x0102030405060708
    body = struct.pack('>B3xIII16sII16sH2xIQ8x', 1, 1, 9, 2, bytes([0x33]) * 16,
                       8, 3, bytes([0x22]) * 16, 2, 18, nonce)
    if len(body) != contract['body_bytes'] or body != bytes.fromhex(vector['body_hex']):
        raise SystemExit('Restart Wake canonical body differs')
    signed = b'UCN6-PEER-RESTART-WAKE-V1' + body
    if hashlib.sha256(signed).hexdigest().upper() != vector['signed_input_sha256']:
        raise SystemExit('Restart Wake signature-domain digest differs')
    if contract['signature_domain'].encode('ascii') != signed[:25]:
        raise SystemExit('Restart Wake signature-domain contract differs')
    for proof_bytes in (16, 64):
        logical = body + bytes([proof_bytes]) + bytes(range(1, proof_bytes + 1))
        fragments = []
        for index in range(2):
            start = 80 * index
            prefix = struct.pack('>BBBBHHBBQ', 1, 4, index, 2, len(logical), start, 80, 0, nonce)
            fragments.append(prefix + logical[start:start + 80])
        if [29 + len(x) for x in fragments] != contract[f'a1_fragment_bytes_proof{proof_bytes}']:
            raise SystemExit('Restart Wake does not fit the frozen A1 size')
        if proof_bytes == 16 and fragments[0][:18] != bytes.fromhex(vector['first_header_proof16']):
            raise SystemExit('Restart Wake first fragment Header differs')
        if proof_bytes == 64 and fragments[1][:18] != bytes.fromhex(vector['last_header_proof64']):
            raise SystemExit('Restart Wake last fragment Header differs')
    if (contract['opcode'], contract['fragment_stage'], contract['ordinary_data_header_added_bytes']) != (27, 4, 0):
        raise SystemExit('Restart Wake registry/ordinary header drift')


def main() -> None:
    with CONTRACT.open(encoding='utf-8') as source:
        contract = json.load(source)
    f = contract['response_golden']
    h = contract['profile']

    def binding(name: str) -> bytes:
        x = f[name]
        return struct.pack('>II16s', x['address'], x['generation'], bytes.fromhex(x['principal_hex']))

    transaction = int(f['transaction_hex'], 16)
    record = (
        struct.pack('>BBBBIHHHH', 1, 2, f['address_bytes'], f['origin_suite'], f['realm'],
                    f['service'], *f['directional_key_ids'], 0)
        + binding('initiator') + binding('responder')
        + struct.pack('>II32sIIQQQQ', f['previous_session'], f['previous_key_generation'],
                      bytes.fromhex(f['previous_transcript_digest_hex']), f['next_session'],
                      f['next_key_generation'], transaction, int(f['initiator_nonce_hex'], 16),
                      int(f['responder_nonce_hex'], 16), f['duration_us'])
    )
    if len(record) != h['record_bytes'] or record != bytes.fromhex(f['record_hex']):
        raise SystemExit('Record144 differs from independent typed input')
    digest = hashlib.sha256(h['signature_domain'].encode('ascii') + record).hexdigest().upper()
    if digest != f['signed_input_sha256']:
        raise SystemExit('signature-domain digest mismatch')

    for proof_bytes in (16, 64):
        logical = record + bytes([proof_bytes]) + bytes(range(1, proof_bytes + 1))
        count = (len(logical) + 63) // 64
        for label, index in [('first', 0), ('last', count - 1)]:
            frame = struct.pack('>HBBBBHHBBQ', 25, 1, 2, index, count, len(logical), 64 * index,
                                64, 0, transaction) + logical[64 * index:64 * (index + 1)]
            if frame != bytes.fromhex(f[f'fragment_{label}_proof{proof_bytes}_hex']):
                raise SystemExit(f'{label} fragment for {proof_bytes}-byte proof differs')

    if h['max_frame_bytes_A0_to_A3'] != [9 + 2 * w + 20 + 64 + 16 for w in range(1, 5)]:
        raise SystemExit('Max control-frame lengths do not match C1 field widths')
    if contract['ordinary_data_header_added_bytes'] != 0:
        raise SystemExit('ordinary header must be unchanged')
    check_recovery(record, digest)
    check_cold(record)
    check_peer_restart_wake()
    print('ORIGIN_REAUTH_ORACLE_OK records=144/184 signed_inputs=2 fragments=8 profiles=4 cold_storage=368 restart_wake=80')


if __name__ == '__main__':
    main()
