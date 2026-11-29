//! Product maintenance for a routed Origin, without renewing any physical Hop.
use super::{
    BackendMaintenance, CryptoProvider, Error, Lifecycle, NativeMaintenance, NativeRoutedBackend,
    PeerTxDriver, Result, RoutedCounterBank, ServiceScope, Source,
};
use crate::{NativeOriginLineage, TypeMatchStorage};
use ucn_native::ServiceUse;
#[cfg(feature = "peer-reauth")]
use ucn_security::AccessDirection;
use ucn_security::{SecurityOwner, SessionHandle};

const MATCH_CONTROL_BYTES: u16 = 56;

/// Fence or inspect one exact independent Origin Session with M6 registered
/// through its live Native Root. Raw siblings in the same Session are included.
pub enum RoutedOriginControl {
    /// Fence every Service and both type-match directions; return whether already drained.
    Fence(SessionHandle),
    /// Observe the physical, protocol and Native barrier without releasing any holder.
    Drained(SessionHandle),
}

/// Trusted product-side staging of a verified, durably activated Origin successor.
/// Not available through the application `CommandPort`; no authentication facts are accepted.
pub struct RoutedOriginHandoff<F> {
    predecessor: SessionHandle,
    stage: F,
}
impl<F> RoutedOriginHandoff<F> {
    /// Use with [`ucn_native::NativeRoot::maintain`] after fencing and stepping to drain.
    /// The staging function receives the attached Security Owner, Crypto Provider and
    /// counter bank, and may run the existing prepare/persist/activate path for this
    /// Origin or return its already-active successor. It must not reenter the Root,
    /// manipulate unrelated owners or submit physical network work. A rejected cutover
    /// does not roll back persistence; the entire old registry group stays fenced.
    /// The product may retain its persistence state between calls and return an error
    /// while that state is pending; a later visit can continue from the same fence.
    pub const fn new(predecessor: SessionHandle, stage: F) -> Self {
        Self { predecessor, stage }
    }
}

struct OriginServices<const E: usize> {
    scopes: [Option<ServiceScope>; E],
    uses: [Option<ServiceUse>; E],
}

fn matching_rows<'r, const E: usize>(
    rows: &'r [TypeMatchStorage],
    old: &'r NativeOriginLineage<E>,
) -> impl Iterator<Item = &'r TypeMatchStorage> {
    rows.iter().filter(|row| {
        row.context.get().is_some_and(|ctx| {
            old.endpoints[ctx.data.slot()].is_some() || old.endpoints[ctx.control.slot()].is_some()
        })
    })
}

impl<
    DR: PeerTxDriver,
    CP: CryptoProvider,
    CB: RoutedCounterBank,
    const P: usize,
    const C: usize,
    const Q: usize,
    const A: usize,
    const E: usize,
    const B: usize,
    const D: usize,
    const V: usize,
    const RR: usize,
    const SS: usize,
    const N: usize,
    const S: usize,
    const R: usize,
    const K: usize,
    const L: usize,
    const T: usize,
    const X: usize,
    const W: usize,
>
    NativeRoutedBackend<
        '_,
        '_,
        '_,
        DR,
        CP,
        CB,
        P,
        C,
        Q,
        A,
        E,
        B,
        D,
        V,
        RR,
        SS,
        N,
        S,
        R,
        K,
        L,
        T,
        X,
        W,
    >
{
    fn origin_services<const CHANNELS: usize>(
        &self,
        old: &NativeOriginLineage<E>,
        facade: &NativeMaintenance<'_, CHANNELS>,
    ) -> Result<OriginServices<E>> {
        let mut batch = OriginServices {
            scopes: [None; E],
            uses: [None; E],
        };
        for (handle, service) in old.endpoints.into_iter().flatten() {
            if let Some(e) = self
                .endpoints
                .iter()
                .flatten()
                .find(|e| e.endpoint == handle)
            {
                let entry = ServiceScope {
                    service,
                    scope: Self::scope(handle)?,
                    source: Source {
                        address: old.peer.address,
                        binding: old.peer.generation,
                        principal_digest: e.principal_digest,
                    },
                };
                if let Some(requirement) = facade.service_use(entry)? {
                    batch.scopes[handle.slot()] = Some(entry);
                    batch.uses[handle.slot()] = Some(requirement);
                }
            }
        }
        let mut rows = matching_rows(self.node.matches, old).peekable();
        if rows.peek().is_none() {
            return Err(Error::NotFound);
        }
        for row in rows {
            let ctx = row.context.get().ok_or(Error::State)?;
            let data = ctx.data.slot();
            let control = ctx.control.slot();
            if old.endpoints[data].is_none()
                || old.endpoints[control].is_none()
                || batch.scopes[control].is_some()
            {
                return Err(Error::State);
            }
            batch.uses[control] = Some(ServiceUse {
                inbound: true,
                outbound: true,
                payload_bytes: MATCH_CONTROL_BYTES,
            });
            let configured = batch.uses[data].as_mut().ok_or(Error::State)?;
            // Disabled typed lanes cannot deliver or transmit even if the
            // Native channel still declares them. Untyped rows keep facade use.
            configured.inbound = row.config.receive;
            configured.outbound = row.config.transmit;
            configured.payload_bytes = configured
                .payload_bytes
                .max(row.config.descriptor.payload_bytes);
        }
        Ok(batch)
    }

    fn origin_drained<const CHANNELS: usize>(
        &self,
        session: SessionHandle,
        old: &NativeOriginLineage<E>,
        batch: &OriginServices<E>,
        facade: &NativeMaintenance<'_, CHANNELS>,
    ) -> Result<bool> {
        if !self.node.independent_origin_drained(session)?
            || matching_rows(self.node.matches, old).any(|row| !row.handoff_quiescent())
        {
            return Ok(false);
        }
        for entry in batch.scopes.into_iter().flatten() {
            if !facade.service_quiescent(entry)? {
                return Ok(false);
            }
        }
        Ok(true)
    }

    fn check_origin_time(&self, now: u64) -> Result<()> {
        if self.lifecycle != Lifecycle::Running || now == 0 || now < self.now {
            return Err(Error::State);
        }
        Ok(())
    }

    #[cfg(feature = "peer-reauth")]
    pub(super) fn validate_origin_retry_margin(
        &self,
        old: SessionHandle,
        window: u64,
    ) -> Result<u64> {
        let lineage = self.node.native_origin_lineage(old)?;
        let mut margin = 0;
        for row in matching_rows(self.node.matches, &lineage) {
            if row.config.timeout_us <= window
                || row.config.retry_us == 0
                || window / row.config.retry_us >= u64::from(row.config.attempts.saturating_sub(1))
            {
                return Err(Error::Config);
            }
            margin = margin.max(row.config.retry_us);
        }
        if margin == 0 {
            Err(Error::Config)
        } else {
            Ok(margin)
        }
    }

    #[cfg(feature = "peer-reauth")]
    pub(super) fn preflight_autonomous_origin<const CHANNELS: usize>(
        &self,
        old: SessionHandle,
        facade: &NativeMaintenance<'_, CHANNELS>,
        allowed: impl Fn(ucn_types::ServiceId, AccessDirection) -> Result<()>,
    ) -> Result<()> {
        let lineage = self.node.native_origin_lineage(old)?;
        let batch = self.origin_services(&lineage, facade)?;
        if !self.origin_drained(old, &lineage, &batch, facade)? {
            return Err(Error::State);
        }
        let local_class = self
            .io
            .capabilities
            .local()
            .0
            .peer
            .max_message_class
            .max_bytes();
        for (slot, item) in lineage.endpoints.iter().enumerate() {
            let Some((handle, service)) = item else {
                continue;
            };
            handle.generation().checked_add(1).ok_or(Error::Exhausted)?;
            let r = batch.uses[slot];
            if r.is_some_and(|v| u32::from(v.payload_bytes) > local_class) {
                return Err(Error::NoSpace);
            }
            if let Some(r) = r {
                self.node
                    .check_origin_payload_room(*handle, r.payload_bytes)?;
            }
            if let Some(r) = r {
                if r.inbound {
                    allowed(*service, AccessDirection::Inbound)?;
                }
                if r.outbound {
                    allowed(*service, AccessDirection::Outbound)?;
                }
            } else {
                allowed(*service, AccessDirection::Inbound).or_else(|error| {
                    if error == Error::Access {
                        allowed(*service, AccessDirection::Outbound)
                    } else {
                        Err(error)
                    }
                })?;
            }
        }
        Ok(())
    }
}

impl<
    DR: PeerTxDriver,
    CP: CryptoProvider,
    CB: RoutedCounterBank,
    const P: usize,
    const C: usize,
    const Q: usize,
    const A: usize,
    const E: usize,
    const B: usize,
    const D: usize,
    const V: usize,
    const RR: usize,
    const SS: usize,
    const N: usize,
    const S: usize,
    const R: usize,
    const K: usize,
    const L: usize,
    const T: usize,
    const X: usize,
    const W: usize,
> BackendMaintenance<RoutedOriginControl>
    for NativeRoutedBackend<
        '_,
        '_,
        '_,
        DR,
        CP,
        CB,
        P,
        C,
        Q,
        A,
        E,
        B,
        D,
        V,
        RR,
        SS,
        N,
        S,
        R,
        K,
        L,
        T,
        X,
        W,
    >
{
    type Output = bool;

    fn maintain<const CHANNELS: usize>(
        &mut self,
        command: RoutedOriginControl,
        facade: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<bool> {
        self.check_origin_time(now)?;
        let old = match command {
            RoutedOriginControl::Fence(old) | RoutedOriginControl::Drained(old) => old,
        };
        let lineage = self.node.native_origin_lineage(old)?;
        let batch = self.origin_services(&lineage, &facade)?;
        if matches!(command, RoutedOriginControl::Fence(_)) {
            let (handle, _) = lineage
                .endpoints
                .iter()
                .flatten()
                .next()
                .ok_or(Error::State)?;
            facade.retire_services_after(&batch.scopes, false, || {
                self.node.fence_origin(*handle, self.io.security, now)?;
                for row in matching_rows(self.node.matches, &lineage) {
                    row.fence();
                }
                Ok(())
            })?;
        }
        self.now = now;
        self.origin_drained(old, &lineage, &batch, &facade)
    }
}

impl<
    'g,
    DR: PeerTxDriver,
    CP: CryptoProvider,
    CB: RoutedCounterBank,
    F: FnOnce(&mut SecurityOwner<'g, S, R>, &mut CP, &mut CB) -> Result<SessionHandle>,
    const P: usize,
    const C: usize,
    const Q: usize,
    const A: usize,
    const E: usize,
    const B: usize,
    const D: usize,
    const V: usize,
    const RR: usize,
    const SS: usize,
    const N: usize,
    const S: usize,
    const R: usize,
    const K: usize,
    const L: usize,
    const T: usize,
    const X: usize,
    const W: usize,
> BackendMaintenance<RoutedOriginHandoff<F>>
    for NativeRoutedBackend<
        '_,
        'g,
        '_,
        DR,
        CP,
        CB,
        P,
        C,
        Q,
        A,
        E,
        B,
        D,
        V,
        RR,
        SS,
        N,
        S,
        R,
        K,
        L,
        T,
        X,
        W,
    >
{
    type Output = SessionHandle;

    fn maintain<const CHANNELS: usize>(
        &mut self,
        command: RoutedOriginHandoff<F>,
        facade: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<SessionHandle> {
        self.check_origin_time(now)?;
        let old = command.predecessor;
        let lineage = self.node.native_origin_lineage(old)?;
        let batch = self.origin_services(&lineage, &facade)?;
        if !self.origin_drained(old, &lineage, &batch, &facade)? {
            return Err(Error::State);
        }
        let local_class = self
            .io
            .capabilities
            .local()
            .0
            .peer
            .max_message_class
            .max_bytes();
        if matching_rows(self.node.matches, &lineage).any(|row| {
            local_class < u32::from(MATCH_CONTROL_BYTES.max(row.config.descriptor.payload_bytes))
        }) {
            return Err(Error::NoSpace);
        }
        let next = (command.stage)(self.io.security, self.io.crypto, self.io.counters)?;
        self.io.counters.origin(next)?.preview()?; // Capacity proof; do not burn a nonce.
        if !self.origin_drained(old, &lineage, &batch, &facade)? {
            return Err(Error::State);
        }
        facade.retire_services_after(&batch.scopes, true, || {
            let endpoints = self.node.rebind_native_origin(
                old,
                next,
                self.io.identity,
                self.io.security,
                |slot| batch.uses[slot].map(|r| (r.inbound, r.outbound, r.payload_bytes)),
                now,
            )?;
            for entry in self.endpoints.iter_mut().flatten() {
                let slot = entry.endpoint.slot();
                match (lineage.endpoints[slot], endpoints[slot]) {
                    (Some((previous, _)), Some(handle)) if entry.endpoint == previous => {
                        entry.endpoint = handle;
                    }
                    _ => {}
                }
            }
            Ok(())
        })?;
        // Keep closed until the normal match step creates a new transaction.
        self.now = now;
        Ok(next)
    }
}
