//! Retained, bounded Capability reply lane after local Native cutover.
use super::{
    AdapterOwner, C0TransactionId, C0TransactionOwner, CapabilityPhase, CapabilityRuntime,
    CommonHeader, ControlAdmission, CryptoProvider, Error, HeaderContract, HopSequenceOwner,
    JournalPeer, PayloadKind, ProtocolOpcode, Result, SecurityOwner, SecurityPacketWorkspace,
    TxDriver,
};

pub(crate) fn select_prefix(raw: &[u8], width: ucn_types::AddressWidth) -> bool {
    let n = 25 + 2 * width.bytes();
    raw.get(n - 2..n)
        .is_some_and(|op| op == u16::from(ProtocolOpcode::CapabilitySelect).to_be_bytes())
        && CommonHeader::decode(raw).is_ok_and(|header| {
            header.contract == HeaderContract::C0 && header.payload_kind == PayloadKind::Control
        })
}

struct NoNewTransaction;
impl C0TransactionOwner for NoNewTransaction {
    fn preview(&self) -> Result<C0TransactionId> {
        Err(Error::State)
    }
    fn burn(&mut self, _: C0TransactionId) -> Result<()> {
        Err(Error::State)
    }
}

impl<const B: usize> CapabilityRuntime<'_, B> {
    pub(crate) fn native_pending_expired(&self, now: u64) -> bool {
        self.phase == CapabilityPhase::Confirmed
            && (now >= self.deadline
                || matches!(
                    self.capabilities.peer_get(self.reference, now),
                    Err(Error::Timeout)
                ))
    }

    pub(crate) fn close_native_pending(&mut self) {
        self.fence();
    }

    pub(crate) fn retire_native_pending<const L: usize, const T: usize, const X: usize>(
        &mut self,
        adapter: &mut AdapterOwner<'_, L, T, X, B>,
        driver: &mut impl TxDriver,
        now: u64,
    ) -> Result<bool> {
        if self.phase != CapabilityPhase::Fenced {
            return Err(Error::State);
        }
        self.clock(now)?;
        self.retire_inner(adapter, driver, 1, true)?;
        Ok(self.control.is_empty()
            && self.fragments.empty()
            && self.request.as_ref().is_none_or(|r| r.token.is_none())
            && (0..3).all(|i| self.replies.handle_at(i).is_none()))
    }

    #[allow(clippy::too_many_arguments)] // Caller supplies the same Owner set as ordinary routed data.
    pub(crate) fn native_retry_step<
        const S: usize,
        const R: usize,
        const L: usize,
        const T: usize,
        const X: usize,
        const W: usize,
    >(
        &mut self,
        peer: Option<JournalPeer>,
        locator: u32,
        security: &mut SecurityOwner<'_, S, R>,
        adapter: &mut AdapterOwner<'_, L, T, X, B>,
        crypto: &mut impl CryptoProvider,
        hop: Option<&mut dyn HopSequenceOwner>,
        driver: &mut impl TxDriver,
        scratch: &mut SecurityPacketWorkspace<W>,
        now: u64,
    ) -> Result<bool> {
        self.clock(now)?;
        let closing =
            now >= self.deadline || peer.is_none() || self.phase == CapabilityPhase::Fenced;
        if closing {
            self.fence();
        }
        match self.retire_inner(adapter, driver, 5, true) {
            Ok(_) => {}
            // Await the actual completion (including late completion after Unknown cancel).
            // Never let one retained reply prevent the normal routed scheduler from visiting RX.
            Err(Error::InDoubt | Error::State) => return Ok(false),
            Err(error) => return Err(error),
        }
        if closing {
            return Ok((0..3).all(|i| self.replies.handle_at(i).is_none()));
        }
        let peer = peer.ok_or(Error::State)?;
        let width = security.address_width();
        match adapter.rx_claim_prefix(&mut self.raw, |physical, prefix| {
            physical == (peer.link, locator) && select_prefix(prefix, width)
        }) {
            Ok(claim) => {
                adapter.rx_retire(claim.token)?;
                if claim.meta.timestamp_us != 0 && claim.meta.timestamp_us <= now {
                    // No new dispatch or cache updates; only authenticated exact retries.
                    let result =
                        self.admit_mode(peer, security, crypto, scratch, claim.frame_bytes, true);
                    if let Err(Error::InDoubt) = result {
                        return Err(Error::InDoubt);
                    }
                    debug_assert!(!matches!(result, Ok(Some(ControlAdmission::Command(_)))));
                }
            }
            Err(Error::NotFound) => {}
            Err(error) => return Err(error),
        }
        match self.drive_with_hop(
            peer,
            security,
            crypto,
            &mut NoNewTransaction,
            hop,
            adapter,
            driver,
            scratch,
        ) {
            Ok(_) | Err(Error::NoSpace | Error::InDoubt) => {}
            Err(Error::Timeout | Error::Exhausted) => self.fence(),
            Err(error) => return Err(error),
        }
        Ok(false)
    }
}
