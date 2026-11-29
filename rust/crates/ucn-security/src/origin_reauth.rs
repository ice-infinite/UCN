//! Independent routed Origin reauthentication transcript, without a Hop binding.
//! 独立的路由 Origin 续期签名正文，不绑定任何 Hop。

use crate::{Binding, DurabilityBase, Fingerprint, HandshakeCandidate, HandshakeProof};
use ucn_persistence::PersistenceProof;
use ucn_types::{
    AddressWidth, BindingGeneration, Error, HopProfile, NodeAddress, PeerSessionGeneration,
    RealmId, Result, ServiceId,
};

/// Signature domain prefix; 签名域前缀。
pub const ORIGIN_REAUTH_SIGN_DOMAIN: &[u8] = b"UCN6-ORIGIN-REAUTH-V1";
/// Canonical signed record length; 规范签名记录长度。
pub const ORIGIN_REAUTH_RECORD_BYTES: usize = 144;
/// Exact signature input length; 精确签名输入长度。
pub const ORIGIN_REAUTH_SIGN_BYTES: usize =
    ORIGIN_REAUTH_SIGN_DOMAIN.len() + ORIGIN_REAUTH_RECORD_BYTES;
/// Logical message length including a maximum-size proof; 含最大认证证明的逻辑长度。
pub const ORIGIN_REAUTH_MAX_LOGICAL_BYTES: usize = 209;
/// Recovery-only wire/signature domain, never valid for new V1 admission.
pub const ORIGIN_REAUTH_RECOVERY_SIGN_DOMAIN: &[u8] = b"UCN6-ORIGIN-REAUTH-V2";
/// Common V1 fields plus the authenticated responder's historical record selector.
pub const ORIGIN_REAUTH_RECOVERY_RECORD_BYTES: usize = 184;
/// Exact Recovery V2 signing input length.
pub const ORIGIN_REAUTH_RECOVERY_SIGN_BYTES: usize =
    ORIGIN_REAUTH_RECOVERY_SIGN_DOMAIN.len() + ORIGIN_REAUTH_RECOVERY_RECORD_BYTES;
/// Maximum V2 logical bytes including the record and a 64-byte proof.
pub const ORIGIN_REAUTH_RECOVERY_MAX_LOGICAL_BYTES: usize = 249;
/// Maximum fragment bytes excluding the two-byte Opcode; 最大分片长度，不含两字节 Opcode。
pub const ORIGIN_REAUTH_FRAGMENT_BYTES: usize = 82;
/// First of four consecutive dedicated security control opcodes; 四个连续控制码的首值。
pub const ORIGIN_REAUTH_FIRST_OPCODE: u16 = 0x0017;
const MIN_LOGICAL_BYTES: usize = ORIGIN_REAUTH_RECORD_BYTES + 1 + 16;
const FRAGMENT_PREFIX_BYTES: usize = 18;
const STRIDE: usize = 64;

/// Canonical signed record. Successful decoding provides no authentication by itself.
/// 规范签名记录。成功解码本身不代表已认证。
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct OriginReauthRecord {
    /// Hello=0, Challenge=1, Response=2, Accept=3; 阶段。
    pub stage: u8,
    /// Fixed Realm Address width; Realm 地址宽度。
    pub width: AddressWidth,
    /// Unchanged Origin suite; 不变的 Origin 密码套件。
    pub origin_suite: u8,
    /// Realm of both Bindings; 父 Realm。
    pub realm: RealmId,
    /// Exact private control Service; 精确的私有控制服务。
    pub service: ServiceId,
    /// Directional slots [initiator→responder, responder→initiator]; 两个定向槽。
    pub origin_keys: [u16; 2],
    /// Exact initiator Binding; 发起方绑定。
    pub initiator: Binding,
    /// Exact responder Binding; 响应方绑定。
    pub responder: Binding,
    /// Equal durable predecessor Session generation; 共同耐久前驱会话代际。
    pub previous_session: u32,
    /// Equal durable predecessor key generation; 共同耐久前驱密钥代际。
    pub previous_origin_key_generation: u32,
    /// Equal durable predecessor transcript; 共同耐久前驱摘要。
    pub previous_transcript_digest: [u8; 32],
    /// Checked next Session generation; 不回绕的新会话代际。
    pub next_session: u32,
    /// Checked next directional key generation; 不回绕的新密钥代际。
    pub next_origin_key_generation: u32,
    /// Immutable signed transaction; 冻结签名事务号。
    pub transaction: u64,
    /// Fresh initiator nonce; 发起方新鲜 nonce。
    pub initiator_nonce: u64,
    /// Fresh responder nonce, zero only in Hello; 响应方 nonce，仅 Hello 为零。
    pub responder_nonce: u64,
    /// Maximum local Session duration, not a lease renewal; 会话时长，不续租。
    pub session_max_duration_us: u64,
}

impl OriginReauthRecord {
    /// Validates complete structural invariants; 校验全部结构约束。
    /// # Errors
    /// Rejects malformed records and generation exhaustion.
    pub fn validate(self) -> Result<()> {
        if self.stage > 3
            || !matches!(self.origin_suite, 1..=3)
            || self.origin_keys.contains(&0)
            || self.origin_keys.contains(&u16::MAX)
            || self.origin_keys[0] == self.origin_keys[1]
            || self.initiator.address == self.responder.address
            || self.initiator.principal == self.responder.principal
            || self.previous_session == 0
            || self.previous_origin_key_generation == 0
            || self.previous_transcript_digest == [0; 32]
            || self.transaction == 0
            || self.initiator_nonce == 0
            || (self.responder_nonce == 0) != (self.stage == 0)
            || self.session_max_duration_us == 0
            || self.session_max_duration_us > i64::MAX as u64
        {
            return Err(Error::Malformed);
        }
        if self.next_session
            != self
                .previous_session
                .checked_add(1)
                .ok_or(Error::Exhausted)?
            || self.next_origin_key_generation
                != self
                    .previous_origin_key_generation
                    .checked_add(1)
                    .ok_or(Error::Exhausted)?
        {
            return Err(Error::Malformed);
        }
        for binding in [self.initiator, self.responder] {
            NodeAddress::new(binding.address.get(), self.width).map_err(|_| Error::Malformed)?;
            if binding.generation.is_unbound()
                || binding.principal == [0; 16]
                || binding.principal == [255; 16]
            {
                return Err(Error::Malformed);
            }
        }
        Ok(())
    }

    /// Encodes exactly 144 bytes; no output mutation on error. 精确编码，失败不改输出。
    /// # Errors
    /// Rejects malformed records or a non-exact output length.
    pub fn encode(self, out: &mut [u8]) -> Result<()> {
        self.encode_version(out, 1)
    }

    fn encode_version(self, out: &mut [u8], version: u8) -> Result<()> {
        self.validate()?;
        let out: &mut [u8; ORIGIN_REAUTH_RECORD_BYTES] =
            out.try_into().map_err(|_| Error::NoSpace)?;
        out[..4].copy_from_slice(&[version, self.stage, self.width as u8, self.origin_suite]);
        out[4..8].copy_from_slice(&self.realm.get().to_be_bytes());
        out[8..10].copy_from_slice(&self.service.get().to_be_bytes());
        out[10..12].copy_from_slice(&self.origin_keys[0].to_be_bytes());
        out[12..14].copy_from_slice(&self.origin_keys[1].to_be_bytes());
        out[14..16].fill(0);
        for (i, v) in [(16, self.initiator), (40, self.responder)] {
            out[i..i + 4].copy_from_slice(&v.address.get().to_be_bytes());
            out[i + 4..i + 8].copy_from_slice(&v.generation.get().to_be_bytes());
            out[i + 8..i + 24].copy_from_slice(&v.principal);
        }
        out[64..68].copy_from_slice(&self.previous_session.to_be_bytes());
        out[68..72].copy_from_slice(&self.previous_origin_key_generation.to_be_bytes());
        out[72..104].copy_from_slice(&self.previous_transcript_digest);
        out[104..108].copy_from_slice(&self.next_session.to_be_bytes());
        out[108..112].copy_from_slice(&self.next_origin_key_generation.to_be_bytes());
        out[112..120].copy_from_slice(&self.transaction.to_be_bytes());
        out[120..128].copy_from_slice(&self.initiator_nonce.to_be_bytes());
        out[128..136].copy_from_slice(&self.responder_nonce.to_be_bytes());
        out[136..144].copy_from_slice(&self.session_max_duration_us.to_be_bytes());
        Ok(())
    }

    /// Decodes only the exact canonical length; 只接受精确规范长度。
    /// # Errors
    /// Rejects invalid length, reserved fields or impossible values.
    pub fn decode(bytes: &[u8]) -> Result<Self> {
        Self::decode_version(bytes, 1)
    }

    fn decode_version(bytes: &[u8], version: u8) -> Result<Self> {
        let b: &[u8; ORIGIN_REAUTH_RECORD_BYTES] =
            bytes.try_into().map_err(|_| Error::Malformed)?;
        if b[0] != version || b[14..16] != [0, 0] {
            return Err(Error::Malformed);
        }
        let width = AddressWidth::try_from(b[2]).map_err(|_| Error::Malformed)?;
        let u16_at = |i| exact_at(b, i).map(u16::from_be_bytes);
        let u32_at = |i| exact_at(b, i).map(u32::from_be_bytes);
        let u64_at = |i| exact_at(b, i).map(u64::from_be_bytes);
        let binding_at = |i| -> Result<Binding> {
            Ok(Binding {
                address: NodeAddress::new(u32_at(i)?, width).map_err(|_| Error::Malformed)?,
                generation: BindingGeneration::active(u32_at(i + 4)?)
                    .map_err(|_| Error::Malformed)?,
                principal: exact_at(b, i + 8)?,
            })
        };
        let result = Self {
            stage: b[1],
            width,
            origin_suite: b[3],
            realm: RealmId::new(u32_at(4)?).map_err(|_| Error::Malformed)?,
            service: ServiceId::new(u16_at(8)?).map_err(|_| Error::Malformed)?,
            origin_keys: [u16_at(10)?, u16_at(12)?],
            initiator: binding_at(16)?,
            responder: binding_at(40)?,
            previous_session: u32_at(64)?,
            previous_origin_key_generation: u32_at(68)?,
            previous_transcript_digest: exact_at(b, 72)?,
            next_session: u32_at(104)?,
            next_origin_key_generation: u32_at(108)?,
            transaction: u64_at(112)?,
            initiator_nonce: u64_at(120)?,
            responder_nonce: u64_at(128)?,
            session_max_duration_us: u64_at(136)?,
        };
        result.validate()?;
        Ok(result)
    }

    /// Writes the domain and canonical record for the product signer; 写入域分隔签名输入。
    /// # Errors
    /// Rejects any structurally invalid canonical record.
    pub fn signing_message(self, out: &mut [u8; ORIGIN_REAUTH_SIGN_BYTES]) -> Result<()> {
        self.encode(&mut out[ORIGIN_REAUTH_SIGN_DOMAIN.len()..])?;
        out[..ORIGIN_REAUTH_SIGN_DOMAIN.len()].copy_from_slice(ORIGIN_REAUTH_SIGN_DOMAIN);
        Ok(())
    }
}

/// Strictly adjacent histories of one signed Recovery V2 transaction.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct OriginReauthRecoveryRecord {
    /// Base fields: preceding fields are the initiator's actual higher history.
    pub record: OriginReauthRecord,
    /// Responder's actual lower Session generation; zero only in Hello.
    pub responder_session: u32,
    /// Responder's actual lower directional key generation; zero only in Hello.
    pub responder_origin_key_generation: u32,
    /// Responder's actual preceding canonical transcript, all-zero only in Hello.
    pub responder_transcript_digest: [u8; 32],
}

impl OriginReauthRecoveryRecord {
    /// Validate the exact split and checked higher successor, without authenticating it.
    /// # Errors
    /// Wrong stage, unexpected unknown history, reserve or nonadjacent generation rejects.
    pub fn validate(self) -> Result<()> {
        self.record.validate()?;
        if self.record.previous_session < 2 || self.record.previous_origin_key_generation < 2 {
            return Err(Error::Malformed);
        }
        let ok = if self.record.stage == 0 {
            self.responder_session == 0
                && self.responder_origin_key_generation == 0
                && self.responder_transcript_digest == [0; 32]
        } else {
            self.responder_session == self.record.previous_session - 1
                && self.responder_origin_key_generation
                    == self.record.previous_origin_key_generation - 1
                && self.responder_transcript_digest != [0; 32]
        };
        if !ok {
            return Err(Error::Malformed);
        }
        Ok(())
    }

    /// Encode precisely the 184-byte Recovery V2 record.
    /// # Errors
    /// Wrong shape or non-exact output length is rejected without writes.
    pub fn encode(self, out: &mut [u8]) -> Result<()> {
        self.validate()?;
        let out: &mut [u8; ORIGIN_REAUTH_RECOVERY_RECORD_BYTES] =
            out.try_into().map_err(|_| Error::NoSpace)?;
        self.record.encode_version(&mut out[..144], 2)?;
        out[144..148].copy_from_slice(&self.responder_session.to_be_bytes());
        out[148..152].copy_from_slice(&self.responder_origin_key_generation.to_be_bytes());
        out[152..].copy_from_slice(&self.responder_transcript_digest);
        Ok(())
    }

    /// Decode Recovery V2 only; structural success does not constitute identity proof.
    /// # Errors
    /// Wrong version, length, reserve, geometry or generation relationship rejects.
    pub fn decode(bytes: &[u8]) -> Result<Self> {
        let b: &[u8; ORIGIN_REAUTH_RECOVERY_RECORD_BYTES] =
            bytes.try_into().map_err(|_| Error::Malformed)?;
        let result = Self {
            record: OriginReauthRecord::decode_version(&b[..144], 2)?,
            responder_session: u32::from_be_bytes(exact_at(b, 144)?),
            responder_origin_key_generation: u32::from_be_bytes(exact_at(b, 148)?),
            responder_transcript_digest: exact_at(b, 152)?,
        };
        result.validate()?;
        Ok(result)
    }

    /// Write the distinct Recovery V2 signing domain and record.
    /// # Errors
    /// Any invalid structural record rejects without output.
    pub fn signing_message(self, out: &mut [u8; ORIGIN_REAUTH_RECOVERY_SIGN_BYTES]) -> Result<()> {
        let n = ORIGIN_REAUTH_RECOVERY_SIGN_DOMAIN.len();
        self.encode(&mut out[n..])?;
        out[..n].copy_from_slice(ORIGIN_REAUTH_RECOVERY_SIGN_DOMAIN);
        Ok(())
    }
}

fn exact_at<const N: usize>(b: &[u8], i: usize) -> Result<[u8; N]> {
    b.get(i..i + N)
        .ok_or(Error::Malformed)?
        .try_into()
        .map_err(|_| Error::Malformed)
}

/// Locally captured bounds for validating the signatures and deriving one successor.
#[derive(Clone, Copy)]
pub struct OriginReauthSessionPlan {
    /// Exact frozen Response record; 精确且冻结的 Response。
    pub record: OriginReauthRecord,
    /// Direction of the local endpoint; 本地角色。
    pub initiator: bool,
    /// Trusted local start time, never replaced by a retry; 本地可信起点。
    pub started_us: u64,
    /// Minimum current Identity/Authority bound; 当前最小父域截止。
    pub parent_deadline_us: u64,
}

impl OriginReauthSessionPlan {
    /// Derive the local candidate from the actually reloaded predecessor, without changing
    /// its local Link stamps, policy, security profile or keys' directional slots.
    /// # Errors
    /// Different predecessor or invalid deadline/record is rejected.
    pub fn candidate(
        self,
        prior: HandshakeCandidate,
        work: &mut ucn_digest::DigestWorkspace,
    ) -> Result<HandshakeCandidate> {
        let r = self.record;
        let mut signing_message = [0; ORIGIN_REAUTH_SIGN_BYTES];
        r.signing_message(&mut signing_message)?;
        self.derive(
            prior,
            r.previous_session,
            r.previous_origin_key_generation,
            r.previous_transcript_digest,
            ucn_digest::sha256(&signing_message, work),
        )
    }

    fn derive(
        self,
        prior: HandshakeCandidate,
        prev_session: u32,
        prev_key: u32,
        prev_digest: [u8; 32],
        digest: [u8; 32],
    ) -> Result<HandshakeCandidate> {
        let r = self.record;
        let [local, peer] = if self.initiator {
            [r.initiator, r.responder]
        } else {
            [r.responder, r.initiator]
        };
        let ids = if self.initiator {
            r.origin_keys
        } else {
            [r.origin_keys[1], r.origin_keys[0]]
        };
        if r.stage != 2
            || self.started_us == 0
            || self.parent_deadline_us <= self.started_us
            || prior.local != local
            || prior.peer != peer
            || prior.hop_profile != HopProfile::H0
            || prior.hop_tx.is_some()
            || prior.hop_rx.is_some()
            || prior.session_generation.get() != prev_session
            || prior.origin_tx.key_generation != prev_key
            || prior.origin_rx.key_generation != prev_key
            || prior.origin_tx.suite as u8 != r.origin_suite
            || prior.origin_rx.suite != prior.origin_tx.suite
            || [prior.origin_tx.key_id.get(), prior.origin_rx.key_id.get()] != ids
            || prior.transcript_digest != prev_digest
        {
            return Err(Error::Security);
        }
        let expiry = self
            .started_us
            .checked_add(r.session_max_duration_us)
            .ok_or(Error::Exhausted)?
            .min(self.parent_deadline_us);
        let mut next = prior;
        next.session_generation = PeerSessionGeneration::new(r.next_session)?;
        next.origin_tx.key_generation = r.next_origin_key_generation;
        next.origin_rx.key_generation = r.next_origin_key_generation;
        next.origin_fingerprint = Fingerprint::new(exact_at(&digest, 0)?)?;
        next.transcript_digest = digest;
        next.expires_at_us = expiry;
        Ok(next)
    }
}

/// Locally captured lease bounds and the currently signed V2 Response.
#[derive(Clone, Copy)]
pub struct OriginReauthRecoveryPlan {
    /// Current exact split and its expected common successor.
    pub record: OriginReauthRecoveryRecord,
    /// Exact local role, unchanged from V1.
    pub initiator: bool,
    /// Original start of this fresh recovery flight.
    pub started_us: u64,
    /// Existing Identity/Authority deadline, never advanced by recovery.
    pub parent_deadline_us: u64,
}
impl OriginReauthRecoveryPlan {
    /// Derive from local *actual* prior, either higher initiator or lower responder.
    /// # Errors
    /// Incorrect local history, roles, record, or lease returns a rejection.
    pub fn candidate(
        self,
        prior: HandshakeCandidate,
        work: &mut ucn_digest::DigestWorkspace,
    ) -> Result<HandshakeCandidate> {
        let r = self.record;
        let (generation, key, history) = if self.initiator {
            (
                r.record.previous_session,
                r.record.previous_origin_key_generation,
                r.record.previous_transcript_digest,
            )
        } else {
            (
                r.responder_session,
                r.responder_origin_key_generation,
                r.responder_transcript_digest,
            )
        };
        let mut signing_message = [0; ORIGIN_REAUTH_RECOVERY_SIGN_BYTES];
        r.signing_message(&mut signing_message)?;
        OriginReauthSessionPlan {
            record: r.record,
            initiator: self.initiator,
            started_us: self.started_us,
            parent_deadline_us: self.parent_deadline_us,
        }
        .derive(
            prior,
            generation,
            key,
            history,
            ucn_digest::sha256(&signing_message, work),
        )
    }
}

/// Retained local V1 evidence for a single bounded recovery transaction.
#[derive(Clone, Copy)]
pub struct OriginReauthRecoveryEvidence<'a> {
    /// Actual frozen prior canonical flight; normalizes to stage=Response.
    pub previous_flight: OriginReauthSessionPlan,
    /// Foundation baseline used for the original flight, before either side wrote.
    pub original_base: &'a DurabilityBase,
    /// Exact previously authenticated Hello and Challenge signatures, ordered Hello first.
    pub hello_challenge: HandshakeProof<'a>,
    /// Actual timely V1 proof retained by the high side, absent on the low side.
    pub committed: Option<PersistenceProof>,
}

/// Borrowed structural fragment, excluding its enclosing control Opcode.
/// 借用的结构分片，不含外层控制 Opcode。
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct OriginReauthFragment<'a> {
    /// Exact record stage; 精确阶段。
    pub stage: u8,
    /// Zero-based fixed 64-byte stride index; 零基固定步长片号。
    pub index: u8,
    /// Entire signed logical message length; 签名逻辑报文总长度。
    pub total_bytes: u16,
    /// Exact signed transaction; 精确签名事务号。
    pub transaction: u64,
    /// Fragment chunk, exact size for its position; 正文片段，长度由位置决定。
    pub data: &'a [u8],
}

impl OriginReauthFragment<'_> {
    fn validate(self, recovery: bool) -> Result<()> {
        let offset = usize::from(self.index) * STRIDE;
        let total = usize::from(self.total_bytes);
        let allowed = if recovery {
            ORIGIN_REAUTH_RECOVERY_RECORD_BYTES + 1 + 16..=ORIGIN_REAUTH_RECOVERY_MAX_LOGICAL_BYTES
        } else {
            MIN_LOGICAL_BYTES..=ORIGIN_REAUTH_MAX_LOGICAL_BYTES
        };
        if self.stage > 3
            || self.transaction == 0
            || !allowed.contains(&total)
            || offset >= total
            || self.data.len() != (total - offset).min(STRIDE)
        {
            return Err(Error::Malformed);
        }
        Ok(())
    }
}

/// Encodes canonical 18-byte fragment prefix and its chunk; failure writes nothing.
/// 规范编码分片头和片段，失败不写输出。
/// # Errors
/// Invalid fragment geometry or insufficient output rejects.
pub fn encode_origin_reauth_fragment(f: OriginReauthFragment<'_>, out: &mut [u8]) -> Result<usize> {
    encode_fragment(f, out, false)
}

/// Encode the existing fragment envelope carrying a Recovery V2 payload.
/// # Errors
/// Invalid V2 logical length, geometry or short output rejects without writes.
pub fn encode_origin_reauth_recovery_fragment(
    f: OriginReauthFragment<'_>,
    out: &mut [u8],
) -> Result<usize> {
    encode_fragment(f, out, true)
}

fn encode_fragment(f: OriginReauthFragment<'_>, out: &mut [u8], recovery: bool) -> Result<usize> {
    f.validate(recovery)?;
    let n = FRAGMENT_PREFIX_BYTES + f.data.len();
    let out = out.get_mut(..n).ok_or(Error::NoSpace)?;
    let count = u8::try_from(f.total_bytes.div_ceil(64)).map_err(|_| Error::Malformed)?;
    out[..4].copy_from_slice(&[1, f.stage, f.index, count]);
    out[4..6].copy_from_slice(&f.total_bytes.to_be_bytes());
    out[6..8].copy_from_slice(&(u16::from(f.index) * 64).to_be_bytes());
    out[8..10].copy_from_slice(&[64, 0]);
    out[10..18].copy_from_slice(&f.transaction.to_be_bytes());
    out[18..].copy_from_slice(f.data);
    Ok(n)
}

/// Decodes one exact structural fragment; no identity fact is established here.
/// 严格解码单个分片，本步不产生身份凭证。
/// # Errors
/// Rejects noncanonical lengths, indices, offsets or reserved fields.
pub fn decode_origin_reauth_fragment(bytes: &[u8]) -> Result<OriginReauthFragment<'_>> {
    decode_fragment(bytes, false)
}

/// Decode the unchanged bounded fragment envelope for a Recovery V2 payload.
/// # Errors
/// Invalid V2 logical length, geometry or reserve rejects.
pub fn decode_origin_reauth_recovery_fragment(bytes: &[u8]) -> Result<OriginReauthFragment<'_>> {
    decode_fragment(bytes, true)
}

fn decode_fragment(bytes: &[u8], recovery: bool) -> Result<OriginReauthFragment<'_>> {
    if !(19..=ORIGIN_REAUTH_FRAGMENT_BYTES).contains(&bytes.len())
        || bytes[0] != 1
        || bytes[8..10] != [64, 0]
    {
        return Err(Error::Malformed);
    }
    let f = OriginReauthFragment {
        stage: bytes[1],
        index: bytes[2],
        total_bytes: u16::from_be_bytes(exact_at(bytes, 4)?),
        transaction: u64::from_be_bytes(exact_at(bytes, 10)?),
        data: &bytes[18..],
    };
    f.validate(recovery)?;
    if u16::from(bytes[3]) != f.total_bytes.div_ceil(64)
        || u16::from_be_bytes(exact_at(bytes, 6)?) != u16::from(f.index) * 64
    {
        return Err(Error::Malformed);
    }
    Ok(f)
}
