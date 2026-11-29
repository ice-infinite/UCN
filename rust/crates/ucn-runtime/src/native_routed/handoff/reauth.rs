//! Compose the existing Reauth leaf and authenticated Capability cache into the same Root.
use super::{
    BackendMaintenance, Error, Lifecycle, NativeLineage, NativeMaintenance, NativeRoutedBackend,
    PeerTxDriver, Result, RoutePeerHandle, RoutedCounterBank,
};
use crate::bootstrap_runtime::bootstrap_frame_min;
use crate::{CapabilityRuntime, DatagramEndpointHandle, PeerReauthRuntime, RoutedNativeEndpoint};
use ucn_adapter::{AdapterOwner, DriverCancel, DriverSubmit, LinkHandle, TxDriver, TxToken};
use ucn_identity::BindingHandle;
use ucn_identity::IdentityOwner;
use ucn_security::{AclRule, CryptoProvider, SecurityOwner, SecurityPacketWorkspace};
use ucn_types::AddressWidth;

fn check_reauth_mtu<const B: usize>(
    width: AddressWidth,
    physical: usize,
    advertised: u32,
) -> Result<()> {
    let signed = bootstrap_frame_min(width);
    if B > 512
        || B < signed
        || physical < signed.max(usize::try_from(advertised).map_err(|_| Error::Config)?)
    {
        return Err(Error::Config);
    }
    Ok(())
}

/// Trusted Coordinator's exclusive visit of the Reauth lane for an exact fenced peer.
/// The visit runs between Native steps; application callbacks have no access to this port.
pub struct RoutedReauthVisit<F> {
    /// Exact predecessor, not an address or a guessed generation.
    pub predecessor: RoutePeerHandle,
    /// Product work for this one serialized visit. All mutable borrows are visit-local.
    pub visit: F,
}

/// Exclusive visit of one signed C0 lane before the old H1 peer may be fenced.
/// Other C0 traffic, this peer's active H1 data, and siblings remain in the normal RX path.
pub struct RoutedSilentReauthVisit<F> {
    /// Exact active predecessor registration.
    pub predecessor: RoutePeerHandle,
    /// Trusted product's one bounded leaf visit; no mutable Security access.
    pub visit: F,
}

/// Fence the exact peer only after the live leaf proves this transaction's fresh mutual signature.
pub struct RoutedSilentReauthFence<'v, 'id, 'g, const B: usize> {
    /// Exact active predecessor registration.
    pub predecessor: RoutePeerHandle,
    /// The exact leaf, never a caller-supplied boolean.
    pub leaf: &'v PeerReauthRuntime<'id, 'g, B>,
}

/// Abandon exactly one still-unfenced live attempt without disabling shared RX.
pub struct RoutedSilentReauthAbandon<'v, 'id, 'g, const B: usize> {
    /// Active predecessor, left unchanged.
    pub predecessor: RoutePeerHandle,
    /// Exact private leaf; real Driver obligations are retained until terminal.
    pub leaf: &'v mut PeerReauthRuntime<'id, 'g, B>,
}

/// Restricted live maintenance resources; no durable mutation or counter access.
pub struct RoutedSilentReauthIo<
    'v,
    'id,
    'g,
    'i,
    DR,
    const N: usize,
    const S: usize,
    const R: usize,
    const L: usize,
    const T: usize,
    const X: usize,
    const B: usize,
> {
    /// Exact currently active H1 predecessor, used only to bind the fresh leaf.
    pub previous: crate::JournalPeer,
    /// Immutable current Identity.
    pub identity: &'id IdentityOwner<'g, N>,
    /// Exact Identity handles in local/peer order.
    pub parents: [BindingHandle; 2],
    /// Immutable Security required for current-history verification.
    pub security: &'v SecurityOwner<'g, S, R>,
    /// Existing Adapter is leased only for this visit.
    pub adapter: &'v mut AdapterOwner<'i, L, T, X, B>,
    /// Actual directed product driver.
    pub driver: &'v mut DR,
    /// Exact driver discriminator, never accepted as authentication.
    pub locator: u32,
    /// Link/lifetime/capabilities are existing product policy, not inherited remote state.
    pub local_capability: ucn_capability::CapabilityRecord,
}

/// Trusted Host request to reopen the exact fenced predecessor's physical Link slot.
/// The original Native registration remains fenced. Only after prior leaves and
/// physical work have retired may a strictly newer Link host a fresh signed leaf.
/// Reject a shared slot with any other routed peer, stale Identity parents, busy
/// Adapter, or policy-incompatible MTU. Do not call raw Adapter reopen via the leaf.
#[derive(Clone, Copy)]
pub struct RoutedLinkReopen {
    /// Exact fenced routed registration; never an address or locator supplied by the caller.
    pub predecessor: RoutePeerHandle,
    /// Strictly newer physical instance generation for the same Adapter slot.
    pub new_instance_generation: u32,
    /// New Driver frame MTU; it must still accommodate the existing local policy.
    pub mtu: usize,
}

/// Existing product owners borrowed for one Reauth visit, not a second protocol stack.
pub struct RoutedReauthIo<
    'v,
    'id,
    'g,
    'i,
    DR,
    CP,
    CB,
    const N: usize,
    const S: usize,
    const R: usize,
    const L: usize,
    const T: usize,
    const X: usize,
    const B: usize,
    const W: usize,
> {
    /// Exact predecessor used to scope the leaf.
    pub previous: crate::JournalPeer,
    /// Actual Link to give to this leaf; may be a trusted newer generation than `previous.link`.
    pub link: LinkHandle,
    /// Number of current Origin registrations under the exact predecessor.
    pub endpoint_count: usize,
    /// Exact previously registered live Identity handles.
    pub parents: [BindingHandle; 2],
    /// Existing immutable Identity Owner (leaf may borrow it permanently).
    pub identity: &'id IdentityOwner<'g, N>,
    /// Existing security slots; no synthetic current-session view.
    pub security: &'v mut SecurityOwner<'g, S, R>,
    /// Unique physical owner, exclusively leased for the visit.
    pub adapter: &'v mut AdapterOwner<'i, L, T, X, B>,
    /// Real bound physical neighbour locator.
    pub locator: u32,
    /// Existing local Capability Record; never copy the predecessor's remote Profile.
    pub local_capability: ucn_capability::CapabilityRecord,
    /// Existing product provider.
    pub crypto: &'v mut CP,
    /// Existing unique counters; product provisions a new exact Session only.
    pub counters: &'v mut CB,
    /// Existing physical driver.
    pub driver: &'v mut DR,
    /// Existing fixed packet workspace.
    pub scratch: &'v mut SecurityPacketWorkspace<W>,
}

/// Resolve one exact external leaf before the Root can stop.
pub enum RoutedReauthResolution<'v, 'id, 'g, const B: usize> {
    /// Replace the original with a real durable, confirmed successor.
    Adopt {
        /// Exact original routed registration.
        predecessor: RoutePeerHandle,
        /// Existing leaf that completed actual durability and Capability negotiation.
        successor: &'v mut PeerReauthRuntime<'id, 'g, B>,
    },
    /// Correct only the rejected Service's data ACL on an unpublished same-Link successor.
    /// On a reopened Link, retire the failed candidate and run a fresh signed exchange.
    /// Run `Adopt` again afterwards; this does not publish any Service.
    RepairDataAcl {
        /// Exact original fenced registration.
        predecessor: RoutePeerHandle,
        /// Same live successor whose group preflight reported missing authorization.
        successor: &'v mut PeerReauthRuntime<'id, 'g, B>,
        /// Immutable replacement table: exact old prefix, then new data grants.
        rules: &'g [AclRule],
    },
    /// Release a stopped, physically and durably retired leaf; leave the predecessor fenced.
    ReleaseStopped {
        /// Exact original routed registration.
        predecessor: RoutePeerHandle,
        /// Stopped leaf, whose holders are still validated rather than discarded.
        leaf: &'v mut PeerReauthRuntime<'id, 'g, B>,
    },
    /// Stop and retire a confirmed but unpublished successor at its original expiry.
    /// `State` before expiry or while the exact lane still holds work; retry between Native steps.
    /// `InDoubt` from cancellation retains the token until the real completion is reported.
    ExpirePending {
        /// Exact fenced routed registration (not the never-published successor).
        predecessor: RoutePeerHandle,
        /// Exact expired staged leaf, retained until physical obligations have retired.
        leaf: &'v mut PeerReauthRuntime<'id, 'g, B>,
    },
}

enum Action<'g> {
    Adopt,
    Repair(&'g [AclRule]),
    Release,
    Expire,
}

impl<'v, 'id, 'g, const B: usize> RoutedReauthResolution<'v, 'id, 'g, B> {
    fn into_parts(
        self,
    ) -> (
        RoutePeerHandle,
        &'v mut PeerReauthRuntime<'id, 'g, B>,
        Action<'g>,
    ) {
        match self {
            Self::Adopt {
                predecessor,
                successor,
            } => (predecessor, successor, Action::Adopt),
            Self::RepairDataAcl {
                predecessor,
                successor,
                rules,
            } => (predecessor, successor, Action::Repair(rules)),
            Self::ReleaseStopped { predecessor, leaf } => (predecessor, leaf, Action::Release),
            Self::ExpirePending { predecessor, leaf } => (predecessor, leaf, Action::Expire),
        }
    }
}

/// Product-owned fixed continuation storage, provisioned before enabling responder reauth.
/// Contains one existing Capability runtime, not a second Adapter or data queue.
pub struct NativeRetryStorage<'g, const B: usize> {
    peer: Option<(RoutePeerHandle, u32)>,
    capability: Option<CapabilityRuntime<'g, B>>,
}
impl<const B: usize> NativeRetryStorage<'_, B> {
    /// Empty storage, usable without allocation.
    #[must_use]
    pub const fn new() -> Self {
        Self {
            peer: None,
            capability: None,
        }
    }
    pub(in crate::native_routed) const fn active(&self) -> bool {
        self.capability.is_some()
    }
    pub(super) fn owns(&self, handle: RoutePeerHandle) -> bool {
        self.active() && self.peer.is_some_and(|(peer, _)| peer == handle)
    }
}
impl<const B: usize> Default for NativeRetryStorage<'_, B> {
    fn default() -> Self {
        Self::new()
    }
}

struct ReplyDriver<'a, D>(&'a mut D, u32);
impl<D: PeerTxDriver> TxDriver for ReplyDriver<'_, D> {
    fn submit(&mut self, link: LinkHandle, bytes: &[u8], token: TxToken) -> DriverSubmit {
        self.0.submit_peer(link, self.1, bytes, token)
    }
    fn cancel(&mut self, token: TxToken) -> DriverCancel {
        self.0.cancel(token)
    }
}

impl<
    'a,
    'g,
    'i,
    DR: PeerTxDriver,
    CP: CryptoProvider,
    CB: RoutedCounterBank,
    F,
    O,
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
> BackendMaintenance<RoutedSilentReauthVisit<F>>
    for NativeRoutedBackend<
        'a,
        'g,
        'i,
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
where
    F: for<'v> FnOnce(
        RoutedSilentReauthIo<'v, 'a, 'g, 'i, DR, N, S, R, L, T, X, B>,
        u64,
    ) -> Result<O>,
{
    type Output = O;

    fn maintain<const CHANNELS: usize>(
        &mut self,
        command: RoutedSilentReauthVisit<F>,
        _: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<O> {
        if self.lifecycle != Lifecycle::Running
            || now < self.now
            || self.retry_active()
            || self.reauth_expiring.is_some()
            || self.reauth_link.is_some()
            || self.origin_reauth_lease.is_some()
            || self.reauth_lane.is_some_and(|h| h != command.predecessor)
        {
            return Err(Error::State);
        }
        let old = self.node.native_lineage(command.predecessor)?;
        self.node.native_retry_peer(
            command.predecessor,
            self.io.identity,
            self.io.security,
            self.io.capabilities,
            self.io.adapter,
            now,
        )?;
        let link = self.renewal_link(command.predecessor, &old)?;
        let mut local_capability = self.io.capabilities.local().0;
        check_reauth_mtu::<B>(
            self.io.security.address_width(),
            self.io.adapter.link_mtu(link)?,
            local_capability.link.link_frame_mtu,
        )?;
        local_capability.link.link_instance_generation = link.instance_generation();
        self.node
            .reserve_restart_reauth_rx(link, old.locator, self.io.security.address_width());
        self.reauth_lane = Some(command.predecessor);
        self.now = now;
        (command.visit)(
            RoutedSilentReauthIo {
                previous: old.peer,
                identity: self.io.identity,
                parents: old.parents,
                security: self.io.security,
                adapter: self.io.adapter,
                driver: self.io.driver,
                locator: old.locator,
                local_capability,
            },
            now,
        )
    }
}

impl<
    'g,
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
> BackendMaintenance<RoutedSilentReauthFence<'_, '_, 'g, B>>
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
    type Output = bool;
    fn maintain<const CHANNELS: usize>(
        &mut self,
        command: RoutedSilentReauthFence<'_, '_, 'g, B>,
        scopes: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<bool> {
        let old = self.node.native_lineage(command.predecessor)?;
        let link = self.renewal_link(command.predecessor, &old)?;
        if self.reauth_lane != Some(command.predecessor)
            || !self.node.owns_restart_reauth_rx(
                link,
                old.locator,
                self.io.security.address_width(),
            )
            || !command
                .leaf
                .matches_native_lane(link, old.locator, old.parents)
        {
            return Err(Error::State);
        }
        command
            .leaf
            .check_live_fence(old.peer.session, self.io.adapter, self.io.security, now)?;
        let drained = self.maintain(
            crate::RoutedPeerControl::Fence(command.predecessor),
            scopes,
            now,
        )?;
        self.node.reserve_reauth_rx(Some((link, old.locator, None)));
        Ok(drained)
    }
}

impl<
    'g,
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
> BackendMaintenance<RoutedSilentReauthAbandon<'_, '_, 'g, B>>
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
    type Output = bool;
    fn maintain<const CHANNELS: usize>(
        &mut self,
        command: RoutedSilentReauthAbandon<'_, '_, 'g, B>,
        _: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<bool> {
        let old = self.node.native_lineage(command.predecessor)?;
        let link = self.renewal_link(command.predecessor, &old)?;
        if self.lifecycle != Lifecycle::Running
            || now < self.now
            || self.reauth_lane != Some(command.predecessor)
            || !self.node.owns_restart_reauth_rx(
                link,
                old.locator,
                self.io.security.address_width(),
            )
            || !command
                .leaf
                .matches_native_lane(link, old.locator, old.parents)
        {
            return Err(Error::State);
        }
        // Authority and Capability may already have expired. Retirement is
        // scoped by the exact previously selected lane, never live permission.
        self.now = now;
        let mut driver = ReplyDriver(self.io.driver, old.locator);
        let quiet =
            command
                .leaf
                .abandon_unfenced(old.peer.session, self.io.adapter, &mut driver, now)?;
        if quiet {
            self.node.reserve_reauth_rx(None);
            self.reauth_lane = None;
        }
        Ok(quiet)
    }
}

impl<
    'a,
    'g,
    'i,
    DR: PeerTxDriver,
    CP: CryptoProvider,
    CB: RoutedCounterBank,
    F,
    O,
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
> BackendMaintenance<RoutedReauthVisit<F>>
    for NativeRoutedBackend<
        'a,
        'g,
        'i,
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
where
    F: for<'v> FnOnce(
        RoutedReauthIo<'v, 'a, 'g, 'i, DR, CP, CB, N, S, R, L, T, X, B, W>,
        u64,
    ) -> Result<O>,
{
    type Output = O;
    fn maintain<const CHANNELS: usize>(
        &mut self,
        command: RoutedReauthVisit<F>,
        scopes: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<O> {
        let old = self.renewal_scope(command.predecessor, &scopes, now)?;
        if self.retry_active()
            || self.reauth_expiring.is_some()
            || self.origin_reauth_lease.is_some()
            || self.reauth_lane.is_some_and(|h| h != command.predecessor)
        {
            return Err(Error::State);
        }
        let link = self.renewal_link(command.predecessor, &old)?;
        if self.reauth_lane.is_none() {
            // A first visit must be able to start a leaf. Keep an already-attached
            // lane usable for retirement even if its Link or Identity later fences.
            check_reauth_mtu::<B>(
                self.io.security.address_width(),
                self.io.adapter.link_mtu(link)?,
                self.io.capabilities.local().0.link.link_frame_mtu,
            )?;
            if self.reauth_link.is_some() {
                self.node
                    .check_native_link_reopen(command.predecessor, self.io.identity, now)?;
            }
            self.node.reserve_reauth_rx(Some((link, old.locator, None)));
            self.reauth_lane = Some(command.predecessor);
        }
        let mut local_capability = self.io.capabilities.local().0;
        local_capability.link.link_instance_generation = link.instance_generation();
        self.now = now;
        (command.visit)(
            RoutedReauthIo {
                previous: old.peer,
                link,
                endpoint_count: old.endpoints.iter().flatten().count(),
                parents: old.parents,
                identity: self.io.identity,
                security: self.io.security,
                adapter: self.io.adapter,
                locator: old.locator,
                local_capability,
                crypto: self.io.crypto,
                counters: self.io.counters,
                driver: self.io.driver,
                scratch: self.io.scratch,
            },
            now,
        )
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
> BackendMaintenance<RoutedLinkReopen>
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
    type Output = LinkHandle;

    fn maintain<const CHANNELS: usize>(
        &mut self,
        command: RoutedLinkReopen,
        scopes: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<LinkHandle> {
        let old = self.renewal_scope(command.predecessor, &scopes, now)?;
        if self.reauth_lane.is_some()
            || self.reauth_expiring.is_some()
            || self.retry_active()
            || self.origin_reauth_lease.is_some()
        {
            return Err(Error::State);
        }
        self.node
            .check_native_link_reopen(command.predecessor, self.io.identity, now)?;
        let current = self.renewal_link(command.predecessor, &old)?;
        check_reauth_mtu::<B>(
            self.io.security.address_width(),
            command.mtu,
            self.io.capabilities.local().0.link.link_frame_mtu,
        )?;
        // A reopen must never erase a leaf's private holders or turn old physical
        // obligations into a result. The Adapter checks RX under its publication gate.
        let next = self.io.adapter.reopen_idle_link(
            current,
            command.new_instance_generation,
            command.mtu,
        )?;
        self.reauth_link = Some((command.predecessor, next));
        self.now = now;
        Ok(next)
    }
}

impl<
    'g,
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
> BackendMaintenance<RoutedReauthResolution<'_, '_, 'g, B>>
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
    type Output = RoutePeerHandle;

    fn maintain<const CHANNELS: usize>(
        &mut self,
        command: RoutedReauthResolution<'_, '_, 'g, B>,
        scopes: NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<Self::Output> {
        let (predecessor, successor, action) = command.into_parts();
        let old = self.renewal_scope(predecessor, &scopes, now)?;
        let link = self.renewal_link(predecessor, &old)?;
        self.check_attached_reauth(predecessor, successor, &old, link, &action)?;
        let repair = match action {
            Action::Release | Action::Expire => {
                self.retire_reauth_lane(successor, &action, now)?;
                return Ok(predecessor);
            }
            Action::Repair(rules) => {
                Some((rules, successor.native_acl_blocked.ok_or(Error::State)?))
            }
            Action::Adopt => None,
        };
        let batch = self.lifecycle_services(&old, &scopes)?;
        let retry = if successor.retains_native_reply() {
            let storage = self.native_retry.as_deref_mut().ok_or(Error::Config)?;
            if storage.active() {
                return Err(Error::State);
            }
            Some(storage)
        } else {
            None
        };
        let (peer, source, reference, class) =
            successor.ready_for_native(self.io.adapter, self.io.security, now)?;
        let auth = self.io.security.authenticated_peer_view(
            peer.session,
            peer.facts,
            peer.link.slot() + 1,
        )?;
        let staged = self.io.capabilities.stage_native_cached_successor(
            old.capability,
            source,
            auth,
            now,
        )?;
        if staged.reference() != reference {
            return Err(Error::Security);
        }
        if let Some((rules, service)) = repair {
            self.io.security.repair_staged_data_acl(
                old.peer.session,
                peer.session,
                service,
                rules,
                peer.facts,
            )?;
            successor.native_acl_blocked = None;
            return Ok(predecessor); // uncommitted Capability replacement drops without publication
        }
        // Keep the exact facade borrow through preflight and commit. A rejected
        // Service cannot retire a queued target or replace any sibling registration.
        let mut acl_blocked = None;
        let applied = scopes.retire_services_after(&batch.scopes, true, || {
            self.node.rebind_native_neighbor(
                predecessor,
                peer,
                link,
                self.io.identity,
                self.io.security,
                source,
                reference,
                usize::try_from(class.max_bytes()).map_err(|_| Error::Config)?,
                |slot| batch.requirements[slot].map(|r| (r.inbound, r.outbound, r.payload_bytes)),
                &mut acl_blocked,
                self.io.adapter,
                now,
            )
        });
        successor.native_acl_blocked = acl_blocked;
        let (next, endpoints) = applied?;
        staged.publish();
        replace_endpoints(&mut self.endpoints, &old, &endpoints);
        if let Some(retry) = retry {
            successor.finish_native_handoff(Some(&mut retry.capability));
            retry.peer = Some((next, old.locator));
            self.node.reserve_reauth_rx(Some((
                peer.link,
                old.locator,
                Some(self.io.security.address_width()),
            )));
        } else {
            successor.finish_native_handoff(None);
            self.node.reserve_reauth_rx(None);
        }
        self.reauth_lane = None;
        self.reauth_link = None;
        self.now = now;
        Ok(next)
    }
}

fn replace_endpoints<const E: usize>(
    registered: &mut [Option<RoutedNativeEndpoint>; E],
    old: &NativeLineage<E>,
    next: &[Option<DatagramEndpointHandle>; E],
) {
    for entry in registered.iter_mut().flatten() {
        let slot = entry.endpoint.slot();
        if old.endpoints[slot].is_some_and(|(previous, _)| previous == entry.endpoint) {
            if let Some(endpoint) = next[slot] {
                entry.endpoint = endpoint;
            }
        }
    }
}

impl<
    'g,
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
    fn check_attached_reauth(
        &self,
        predecessor: RoutePeerHandle,
        successor: &PeerReauthRuntime<'_, '_, B>,
        old: &NativeLineage<E>,
        link: LinkHandle,
        action: &Action<'_>,
    ) -> Result<()> {
        if self.reauth_lane != Some(predecessor)
            || !successor.matches_native_lane(link, old.locator, old.parents)
            || self.reauth_expiring.is_some_and(|session| {
                !matches!(action, Action::Expire)
                    || successor.native_expiry_handle() != Some(session)
            })
        {
            return Err(Error::State);
        }
        Ok(())
    }

    fn renewal_link(
        &self,
        predecessor: RoutePeerHandle,
        old: &NativeLineage<E>,
    ) -> Result<LinkHandle> {
        let link = match self.reauth_link {
            None => old.peer.link,
            Some((scope, link)) if scope == predecessor => link,
            Some(_) => return Err(Error::State),
        };
        if self.io.adapter.link_handle(usize::from(link.slot()))? != link {
            return Err(Error::State);
        }
        Ok(link)
    }

    fn retire_reauth_lane(
        &mut self,
        successor: &mut PeerReauthRuntime<'_, 'g, B>,
        action: &Action<'_>,
        now: u64,
    ) -> Result<()> {
        if matches!(action, Action::Expire) {
            let finished = successor.expire_native_pending(
                self.io.adapter,
                self.io.security,
                self.io.driver,
                now,
            );
            // Even a returned Driver error can leave this exact candidate fenced and
            // holding work. Do not reopen generic visits until retirement succeeds.
            self.reauth_expiring = successor.native_expiry_handle();
            if !finished? {
                return Err(Error::State);
            }
        } else {
            if !self.io.adapter.tx_is_quiescent() {
                return Err(Error::State);
            }
            successor.retire_stopped_session(self.io.adapter, self.io.security)?;
            self.io.adapter.try_set_rx_enabled(true)?;
        }
        self.node.reserve_reauth_rx(None);
        self.reauth_lane = None;
        self.now = now;
        Ok(())
    }

    pub(in crate::native_routed) fn retry_active(&self) -> bool {
        self.native_retry.as_ref().is_some_and(|s| s.active())
    }
    pub(in crate::native_routed) fn step_native_retry(&mut self, now: u64) -> Result<()> {
        let slot = self.native_retry.as_deref_mut().ok_or(Error::State)?;
        let (handle, locator) = slot.peer.ok_or(Error::State)?;
        let cap = slot.capability.as_mut().ok_or(Error::State)?;
        let mut peer = if self.lifecycle == Lifecycle::Running {
            self.node
                .native_retry_peer(
                    handle,
                    self.io.identity,
                    self.io.security,
                    self.io.capabilities,
                    self.io.adapter,
                    now,
                )
                .ok()
        } else {
            None
        };
        let hop = peer.and_then(|next| {
            self.io
                .counters
                .counters(next.session)
                .ok()
                .map(|(_, hop)| hop)
        });
        if hop.is_none() {
            peer = None;
        }
        let mut driver = ReplyDriver(self.io.driver, locator);
        if cap.native_retry_step(
            peer,
            locator,
            self.io.security,
            self.io.adapter,
            self.io.crypto,
            hop,
            &mut driver,
            self.io.scratch,
            now,
        )? {
            slot.capability = None;
            slot.peer = None;
            self.node.reserve_reauth_rx(None);
        }
        Ok(())
    }

    fn renewal_scope<const CHANNELS: usize>(
        &self,
        predecessor: RoutePeerHandle,
        scopes: &NativeMaintenance<'_, CHANNELS>,
        now: u64,
    ) -> Result<NativeLineage<E>> {
        if self.lifecycle != Lifecycle::Running
            || now < self.now
            || !self.node.neighbor_is_drained(predecessor)?
        {
            return Err(Error::State);
        }
        let old = self.node.native_lineage(predecessor)?;
        let members = self.lifecycle_services(&old, scopes)?.scopes;
        for entry in members.into_iter().flatten() {
            if !scopes.service_quiescent(entry)? {
                return Err(Error::State);
            }
        }
        Ok(old)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn four_byte_address_reopen_needs_signed_control_mtu() {
        assert_eq!(
            check_reauth_mtu::<256>(AddressWidth::A3, 130, 127),
            Err(Error::Config)
        );
        assert_eq!(check_reauth_mtu::<256>(AddressWidth::A3, 131, 127), Ok(()));
        assert_eq!(
            check_reauth_mtu::<256>(AddressWidth::A3, 131, 132),
            Err(Error::Config)
        );
    }
}
