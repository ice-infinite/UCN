//! TEST DOUBLE ONLY: tagged reversible transform to exercise the O2 Provider SPI.
//! Not AES/ChaCha, not a production cipher, and never exported from a library/example.
use super::security;
use std::cell::Cell;
use ucn_security::{
    CryptoProvider, HandshakeCandidate, KeySelector, OpenOriginRequest, SealOriginRequest,
};
use ucn_types::{Error, Result};
pub type FixtureOriginProof = Cell<Option<([u8; 32], [u8; 32])>>;
pub struct TestCrypto(security::Crypto, bool, Option<&'static FixtureOriginProof>);
impl TestCrypto {
    pub const fn new(candidate: HandshakeCandidate) -> Self {
        Self(security::Crypto::for_candidate(candidate), false, None)
    }
    #[allow(
        dead_code,
        reason = "only the mixed routed Reauth fixture supplies matching proof"
    )]
    pub const fn with_origin_reauth_proof(
        mut self,
        proof: Option<&'static FixtureOriginProof>,
    ) -> Self {
        self.2 = proof;
        self
    }
    /// Matches the standalone C routed regression provider, not production HMAC.
    #[allow(
        dead_code,
        reason = "shared by integration binaries; only the mixed mesh selects it"
    )]
    pub const fn with_c_fixture_tag(mut self) -> Self {
        self.1 = true;
        self
    }
    fn c_fixture_tag(k: KeySelector, a: &[u8], p: &[u8]) -> [u8; 16] {
        let mut value = 0x811c_9dc5 ^ k.key_generation ^ u32::from(k.key_id.get()) ^ k.suite as u32;
        for b in a.iter().chain(p) {
            value = (value ^ u32::from(*b)).wrapping_mul(16_777_619);
        }
        core::array::from_fn(|_| {
            value = value.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            (value >> 24) as u8
        })
    }
    fn nonce(&mut self, selector: KeySelector, input: &[u8]) -> Result<[u8; 12]> {
        let mut tag = [0; 16];
        self.0.compute_origin_tag(selector, input, &[], &mut tag)?;
        let mut nonce = [0; 12];
        nonce.copy_from_slice(&tag[..12]);
        Ok(nonce)
    }
}
impl CryptoProvider for TestCrypto {
    fn verify_session_proof(&mut self, c: &HandshakeCandidate, p: &[u8]) -> Result<()> {
        if let Some(proof) = self.2 {
            return match proof.get() {
                Some((digest, expected)) if c.transcript_digest == digest && p == expected => {
                    Ok(())
                }
                _ => Err(Error::Security),
            };
        }
        self.0.verify_session_proof(c, p)
    }
    fn compute_origin_tag(
        &mut self,
        k: KeySelector,
        a: &[u8],
        p: &[u8],
        t: &mut [u8; 16],
    ) -> Result<()> {
        if self.1 {
            *t = Self::c_fixture_tag(k, a, p);
            Ok(())
        } else {
            self.0.compute_origin_tag(k, a, p, t)
        }
    }
    fn verify_origin_tag(
        &mut self,
        k: KeySelector,
        a: &[u8],
        p: &[u8],
        t: &[u8; 16],
    ) -> Result<()> {
        if self.1 {
            if Self::c_fixture_tag(k, a, p) == *t {
                Ok(())
            } else {
                Err(Error::Security)
            }
        } else {
            self.0.verify_origin_tag(k, a, p, t)
        }
    }
    fn seal_origin(&mut self, r: SealOriginRequest<'_>) -> Result<()> {
        if r.plaintext.len() != r.ciphertext.len() {
            return Err(Error::Argument);
        }
        let nonce = self.nonce(r.selector, r.nonce_input)?;
        r.derived_nonce.copy_from_slice(&nonce);
        for (i, (p, c)) in r.plaintext.iter().zip(r.ciphertext.iter_mut()).enumerate() {
            *c = *p ^ nonce[i % 12] ^ 0xA5;
        }
        self.0
            .compute_origin_tag(r.selector, r.aad, r.ciphertext, r.tag)
    }
    fn open_origin(&mut self, r: OpenOriginRequest<'_>) -> Result<()> {
        if r.plaintext.len() != r.ciphertext.len() {
            return Err(Error::Argument);
        }
        self.0
            .verify_origin_tag(r.selector, r.aad, r.ciphertext, r.tag)?;
        let nonce = self.nonce(r.selector, r.nonce_input)?;
        r.derived_nonce.copy_from_slice(&nonce);
        for (i, (p, c)) in r.plaintext.iter_mut().zip(r.ciphertext.iter()).enumerate() {
            *p = *c ^ nonce[i % 12] ^ 0xA5;
        }
        Ok(())
    }
    fn compute_hop_tag(&mut self, k: KeySelector, a: &[u8], t: &mut [u8; 12]) -> Result<()> {
        if self.1 {
            t.copy_from_slice(&Self::c_fixture_tag(k, a, &[])[..12]);
            Ok(())
        } else {
            self.0.compute_hop_tag(k, a, t)
        }
    }
    fn verify_hop_tag(&mut self, k: KeySelector, a: &[u8], t: &[u8; 12]) -> Result<()> {
        if self.1 {
            if Self::c_fixture_tag(k, a, &[])[..12] == *t {
                Ok(())
            } else {
                Err(Error::Security)
            }
        } else {
            self.0.verify_hop_tag(k, a, t)
        }
    }
}
