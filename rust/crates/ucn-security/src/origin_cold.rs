//! The optional product-config record, separate from the Session and wire schemas.
use crate::OriginReauthRecord;
use ucn_types::{Error, Result};

/// Fixed body size of the optional cold Origin recovery witness.
pub const ORIGIN_COLD_EVIDENCE_BYTES: usize = 368;
/// Exact `ProductConfig` schema and Foundation operation kind for the record.
pub const ORIGIN_COLD_EVIDENCE_SCHEMA: u16 = 0x0608;

/// Exact durable target Session tuple and original authority at issuance.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct OriginColdEvidenceBinding {
    /// Static local `SecurityHighWater` domain ID.
    pub session_domain_id: u64,
    /// Record generation after the V1 Session write.
    pub record_generation: u64,
    /// Foundation transaction of that Session write.
    pub foundation_transaction: u64,
    /// Digest of the precise Session body published by this transaction.
    pub session_body_digest: [u8; 16],
    /// Digest read back from the preceding Session at issuance.
    pub previous_body_digest: [u8; 16],
    /// Principal of the current Realm address authority.
    pub authority_principal: [u8; 16],
    /// Generation of the current Realm address authority.
    pub authority_generation: u32,
}

/// Structurally verified canonical body. This is not authorization or a live Session.
#[derive(Clone)]
pub struct OriginColdEvidence([u8; ORIGIN_COLD_EVIDENCE_BYTES]);

impl OriginColdEvidence {
    /// Encode one PREPARED record, with zero pads and one exact signature length.
    ///
    /// # Errors
    /// Rejects a noncanonical V1 Response, identity, generation, ID, digest or proof size.
    pub fn prepared(
        binding: OriginColdEvidenceBinding,
        response: OriginReauthRecord,
        hello: &[u8],
        challenge: &[u8],
    ) -> Result<Self> {
        if !(16..=64).contains(&hello.len()) || hello.len() != challenge.len() {
            return Err(Error::Argument);
        }
        let mut out = [0; ORIGIN_COLD_EVIDENCE_BYTES];
        out[..8].copy_from_slice(b"ORC1\x01\x01\x00\x00");
        out[6] = u8::try_from(hello.len()).map_err(|_| Error::Argument)?;
        out[8..16].copy_from_slice(&binding.session_domain_id.to_be_bytes());
        out[16..24].copy_from_slice(&binding.record_generation.to_be_bytes());
        out[24..32].copy_from_slice(&binding.foundation_transaction.to_be_bytes());
        out[32..48].copy_from_slice(&binding.session_body_digest);
        out[48..64].copy_from_slice(&binding.previous_body_digest);
        out[64..80].copy_from_slice(&binding.authority_principal);
        out[80..84].copy_from_slice(&binding.authority_generation.to_be_bytes());
        response.encode(&mut out[96..240])?;
        out[240..240 + hello.len()].copy_from_slice(hello);
        out[304..304 + challenge.len()].copy_from_slice(challenge);
        let result = Self(out);
        result.validate()?;
        Ok(result)
    }

    fn validate(&self) -> Result<()> {
        let v = &self.0;
        let binding = self.binding();
        if &v[..5] != b"ORC1\x01"
            || !matches!(v[5], 1 | 2)
            || !(16..=64).contains(&v[6])
            || v[7] != 0
            || v[84..88] != [0; 4]
            || v[240 + usize::from(v[6])..304].iter().any(|b| *b != 0)
            || v[304 + usize::from(v[6])..].iter().any(|b| *b != 0)
            || binding.session_domain_id == 0
            || binding.record_generation == 0
            || binding.foundation_transaction == 0
            || binding.session_body_digest == [0; 16]
            || binding.previous_body_digest == [0; 16]
            || binding.authority_principal == [0; 16]
            || binding.authority_principal == [255; 16]
            || binding.authority_generation == 0
        {
            return Err(Error::Malformed);
        }
        let tx = Self::u64_at(v, 88);
        let response = self.response()?;
        if response.stage != 2
            || (v[5] == 1 && tx != 0)
            || (v[5] == 2 && tx <= response.transaction)
        {
            return Err(Error::Malformed);
        }
        Ok(())
    }

    /// Decode and structurally verify one exact canonical record.
    ///
    /// # Errors
    /// Rejects any different size, version, phase, or noncanonical content.
    pub fn decode(body: &[u8]) -> Result<Self> {
        let result = Self(body.try_into().map_err(|_| Error::Malformed)?);
        result.validate()?;
        Ok(result)
    }

    fn u64_at(bytes: &[u8; ORIGIN_COLD_EVIDENCE_BYTES], offset: usize) -> u64 {
        let mut value = [0; 8];
        value.copy_from_slice(&bytes[offset..offset + 8]);
        u64::from_be_bytes(value)
    }

    /// The Foundation domain and exact Session tuple bound by the record.
    #[must_use]
    pub fn binding(&self) -> OriginColdEvidenceBinding {
        let mut out = OriginColdEvidenceBinding {
            session_domain_id: Self::u64_at(&self.0, 8),
            record_generation: Self::u64_at(&self.0, 16),
            foundation_transaction: Self::u64_at(&self.0, 24),
            session_body_digest: [0; 16],
            previous_body_digest: [0; 16],
            authority_principal: [0; 16],
            authority_generation: 0,
        };
        out.session_body_digest.copy_from_slice(&self.0[32..48]);
        out.previous_body_digest.copy_from_slice(&self.0[48..64]);
        out.authority_principal.copy_from_slice(&self.0[64..80]);
        out.authority_generation =
            u32::from_be_bytes([self.0[80], self.0[81], self.0[82], self.0[83]]);
        out
    }

    /// The original canonical stage-2 V1 content.
    ///
    /// # Errors
    /// Returns malformed if the canonical Response cannot be decoded.
    pub fn response(&self) -> Result<OriginReauthRecord> {
        OriginReauthRecord::decode(&self.0[96..240])
    }

    /// Exact local Hello proof bytes, without padding.
    #[must_use]
    pub fn hello_proof(&self) -> &[u8] {
        &self.0[240..240 + usize::from(self.0[6])]
    }

    /// Exact peer Challenge proof bytes, without padding.
    #[must_use]
    pub fn challenge_proof(&self) -> &[u8] {
        &self.0[304..304 + usize::from(self.0[6])]
    }

    /// Full fixed canonical Foundation body.
    #[must_use]
    pub const fn as_bytes(&self) -> &[u8; ORIGIN_COLD_EVIDENCE_BYTES] {
        &self.0
    }

    /// The already consumed transaction or `None` for PREPARED.
    #[must_use]
    pub fn consumed_transaction(&self) -> Option<u64> {
        (self.0[5] == 2).then(|| Self::u64_at(&self.0, 88))
    }

    /// Build the sole permitted consume transition. Caller must persist and verify it.
    ///
    /// # Errors
    /// A previously consumed or nonincreasing transaction is rejected.
    pub fn consume(mut self, transaction: u64) -> Result<Self> {
        if self.consumed_transaction().is_some() || transaction <= self.response()?.transaction {
            return Err(Error::Replay);
        }
        self.0[5] = 2;
        self.0[88..96].copy_from_slice(&transaction.to_be_bytes());
        Ok(self)
    }
}
