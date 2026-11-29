//! Local Native lifecycle control. Application handles never borrow the protocol owners.
use super::{
    CryptoProvider, Error, Lifecycle, NativeRoutedBackend, PeerTxDriver, Result, RoutedCounterBank,
    Source,
};
use crate::{NativeLineage, RoutePeerHandle};
#[cfg(feature = "peer-reauth")]
use ucn_native::ServiceUse;
use ucn_native::{BackendMaintenance, NativeMaintenance, ServiceScope};

mod origin;
pub use origin::*;
#[cfg(feature = "peer-reauth")]
mod autonomous_origin;
#[cfg(feature = "peer-reauth")]
pub use autonomous_origin::*;
#[cfg(feature = "peer-reauth")]
mod reauth;
#[cfg(feature = "peer-reauth")]
pub use reauth::*;

/// Product-side maintenance of an exact routed neighbour, outside application callbacks.
pub enum RoutedPeerControl {
    /// Fence actual Security, routed work, and queued Native actions for this generation.
    Fence(RoutePeerHandle),
    /// Query the union of actual routed and Native obligations.
    Drained(RoutePeerHandle),
}
struct ServiceBatch<const E: usize> {
    scopes: [Option<ServiceScope>; E],
    #[cfg(feature = "peer-reauth")]
    requirements: [Option<ServiceUse>; E],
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
    fn lifecycle_services<const CHANNELS: usize>(
        &self,
        old: &NativeLineage<E>,
        facade: &NativeMaintenance<'_, CHANNELS>,
    ) -> Result<ServiceBatch<E>> {
        let mut scopes = [None; E];
        #[cfg(feature = "peer-reauth")]
        let mut use_ = [None; E];
        for (handle, service) in old.endpoints.into_iter().flatten() {
            let Some(e) = self
                .endpoints
                .iter()
                .flatten()
                .find(|e| e.endpoint == handle)
            else {
                continue;
            };
            let entry = ServiceScope {
                service,
                scope: Self::scope(handle)?,
                source: Source {
                    address: old.peer.facts.peer.address,
                    binding: old.peer.facts.peer.generation,
                    principal_digest: e.principal_digest,
                },
            };
            let requirement = facade.service_use(entry)?;
            #[cfg(feature = "peer-reauth")]
            if self.node.matches.iter().any(|row| {
                row.context
                    .get()
                    .is_some_and(|ctx| ctx.control.slot() == handle.slot())
            }) {
                use_[handle.slot()] = Some(ServiceUse {
                    inbound: true,
                    outbound: true,
                    payload_bytes: 56,
                });
            }
            if requirement.is_some() {
                scopes[handle.slot()] = Some(entry);
                #[cfg(feature = "peer-reauth")]
                {
                    use_[handle.slot()] = requirement;
                }
            }
        }
        Ok(ServiceBatch {
            scopes,
            #[cfg(feature = "peer-reauth")]
            requirements: use_,
        })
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
> BackendMaintenance<RoutedPeerControl>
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
        command: RoutedPeerControl,
        scopes: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<bool> {
        if self.lifecycle != Lifecycle::Running || now < self.now {
            return Err(Error::State);
        }
        let handle = match command {
            RoutedPeerControl::Fence(h) | RoutedPeerControl::Drained(h) => h,
        };
        let members = self
            .lifecycle_services(&self.node.native_lineage(handle)?, &scopes)?
            .scopes;
        if matches!(command, RoutedPeerControl::Fence(_)) {
            scopes.retire_services_after(&members, false, || {
                self.node.fence_neighbor(handle, self.io.security, now)
            })?;
            let lineage = self.node.native_lineage(handle)?;
            for row in self.node.matches {
                if row
                    .context
                    .get()
                    .is_some_and(|ctx| lineage.endpoints[ctx.data.slot()].is_some())
                {
                    row.fence();
                }
            }
        }
        self.now = now;
        #[cfg(feature = "peer-reauth")]
        if self.native_retry.as_ref().is_some_and(|s| s.owns(handle)) {
            return Ok(false);
        }
        for entry in members.into_iter().flatten() {
            if !scopes.service_quiescent(entry)? {
                return Ok(false);
            }
        }
        self.node.neighbor_is_drained(handle)
    }
}
