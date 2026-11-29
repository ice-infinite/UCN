//! Exact neighbour fence, physical drain and authenticated successor adoption.
//! 精确邻居围栏、真实排空与认证后继接纳；不重建Root、不继承旧路由或Profile。
#[cfg(feature = "native-routed")]
use super::DatagramEndpointHandle;
use super::{
    AdapterOwner, BindingHandle, CapabilityOwner, Error, IdentityOwner, JournalPeer,
    PeerCapabilityRef, Result, RoutePeerHandle, RoutedNode, SecurityOwner,
};

#[cfg(feature = "native-routed")]
#[derive(Clone, Copy)]
pub(crate) struct NativeLineage<const E: usize> {
    pub peer: JournalPeer,
    #[cfg(feature = "peer-reauth")]
    pub parents: [BindingHandle; 2],
    #[cfg(feature = "peer-reauth")]
    pub capability: PeerCapabilityRef,
    #[cfg(feature = "peer-reauth")]
    pub cost: u32,
    #[cfg(feature = "peer-reauth")]
    pub locator: u32,
    pub endpoints: [Option<(DatagramEndpointHandle, ucn_types::ServiceId)>; E],
}

/// Proof of one actual cold H1/Capability installation on its current routed node.
#[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
#[derive(Clone, Copy)]
pub struct RoutedColdH1Permit {
    pub(crate) handle: RoutePeerHandle,
    pub(crate) current: JournalPeer,
    pub(crate) parents: [BindingHandle; 2],
}
#[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
impl RoutedColdH1Permit {
    /// Exact published route neighbour registration.
    #[must_use]
    pub const fn route_peer(self) -> RoutePeerHandle {
        self.handle
    }
    /// Exact published Security and Link view, not an old history snapshot.
    #[must_use]
    pub const fn peer(self) -> JournalPeer {
        self.current
    }
}

struct NeighborRebind {
    handle: RoutePeerHandle,
    link: ucn_routing::LinkRef,
    next: super::RegisteredNeighbor,
    generation: u32,
}

impl<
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
> RoutedNode<'_, P, C, Q, A, E, B, D, V, RR, SS>
{
    /// Publish the first cold-runtime neighbour from real Peer Reauth and authenticated
    /// Capability. No old Session or cached profile is restored.
    /// # Errors
    /// Unconfirmed, stale, unretired, unknown or out-of-capacity input rejects publication.
    #[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
    #[allow(clippy::too_many_arguments)]
    pub fn adopt_cold_h1<
        'gate,
        const N: usize,
        const S: usize,
        const R: usize,
        const K: usize,
        const L: usize,
        const T: usize,
        const X: usize,
    >(
        &mut self,
        leaf: &mut crate::PeerReauthRuntime<'_, 'gate, B>,
        identity: &IdentityOwner<'_, N>,
        security: &SecurityOwner<'gate, S, R>,
        caps: &mut CapabilityOwner<K>,
        adapter: &AdapterOwner<'_, L, T, X, B>,
        cost: u32,
        locator: u32,
        now: u64,
    ) -> Result<RoutedColdH1Permit> {
        let parents = leaf.cold_parent_handles().ok_or(Error::State)?;
        let (peer, source, reference, _) = leaf.ready_for_native(adapter, security, now)?;
        if !leaf.matches_native_lane(peer.link, locator, parents) {
            return Err(Error::Security);
        }
        let auth =
            security.authenticated_peer_view(peer.session, peer.facts, peer.link.slot() + 1)?;
        let staged = caps.stage_cached_initial_peer(source, auth, now)?;
        if staged.reference() != reference {
            return Err(Error::Security);
        }
        let handle = self.register_neighbor(
            peer, parents, identity, security, source, reference, adapter, cost, locator, now,
        )?;
        staged.publish();
        leaf.finish_native_handoff(None);
        Ok(RoutedColdH1Permit {
            handle,
            current: peer,
            parents,
        })
    }

    #[cfg(feature = "native-routed")]
    pub(crate) fn native_lineage(&self, old: RoutePeerHandle) -> Result<NativeLineage<E>> {
        if self.stopped || self.control.gate.is_active() {
            return Err(Error::State);
        }
        let current = self.control.peers[self.control.index(old)?].ok_or(Error::NotFound)?;
        let endpoints = core::array::from_fn(|slot| {
            self.endpoints[slot]
                .filter(|e| e.session == current.peer.session)
                .map(|e| {
                    (
                        DatagramEndpointHandle {
                            owner: self.control.config.owner,
                            slot,
                            generation: self.endpoint_generations[slot],
                        },
                        e.policy.service,
                    )
                })
        });
        Ok(NativeLineage {
            peer: current.peer,
            #[cfg(feature = "peer-reauth")]
            parents: current.parents,
            #[cfg(feature = "peer-reauth")]
            capability: current.capability.peer_ref,
            #[cfg(feature = "peer-reauth")]
            cost: current.link.cost(),
            #[cfg(feature = "peer-reauth")]
            locator: current.discriminator,
            endpoints,
        })
    }
    #[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
    pub(crate) fn check_native_link_reopen<const N: usize>(
        &self,
        handle: RoutePeerHandle,
        identity: &IdentityOwner<'_, N>,
        now: u64,
    ) -> Result<()> {
        let slot = self.control.index(handle)?;
        let old = self.control.peers[slot].as_ref().ok_or(Error::NotFound)?;
        if !self.routes.peer_history_drained(old.link)
            || self.control.peers.iter().enumerate().any(|(i, entry)| {
                i != slot && entry.is_some_and(|p| p.peer.link.slot() == old.peer.link.slot())
            })
        {
            return Err(Error::State);
        }
        Self::check_native_parents(old, identity, now)
    }

    #[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
    fn check_native_parents<const N: usize>(
        old: &super::RegisteredNeighbor,
        identity: &IdentityOwner<'_, N>,
        now: u64,
    ) -> Result<()> {
        if identity.authority_get(now)? != old.authority
            || [
                identity.binding_get(old.parents[0], now)?,
                identity.binding_get(old.parents[1], now)?,
            ] != old.views
        {
            return Err(Error::Security);
        }
        Ok(())
    }

    #[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
    pub(crate) fn rebind_native_neighbor<
        const N: usize,
        const S: usize,
        const R: usize,
        const K: usize,
        const L: usize,
        const T: usize,
        const X: usize,
    >(
        &mut self,
        old: RoutePeerHandle,
        peer: JournalPeer,
        expected_link: super::LinkHandle,
        identity: &IdentityOwner<'_, N>,
        security: &mut SecurityOwner<'_, S, R>,
        source: &CapabilityOwner<K>,
        reference: PeerCapabilityRef,
        max_message_bytes: usize,
        channel_use: impl Fn(usize) -> Option<(bool, bool, u16)>,
        acl_blocked: &mut Option<ucn_types::ServiceId>,
        adapter: &AdapterOwner<'_, L, T, X, B>,
        now: u64,
    ) -> Result<(RoutePeerHandle, [Option<DatagramEndpointHandle>; E])> {
        use ucn_security::AccessDirection;
        let lineage = self.native_lineage(old)?;
        if peer.link != expected_link
            || peer.link.adapter_instance() != lineage.peer.link.adapter_instance()
            || peer.link.slot() != lineage.peer.link.slot()
            || peer.link != lineage.peer.link
                && peer.link.instance_generation() <= lineage.peer.link.instance_generation()
        {
            return Err(Error::State);
        }
        let index = self.control.index(old)?;
        Self::check_native_parents(
            self.control.peers[index].as_ref().ok_or(Error::NotFound)?,
            identity,
            now,
        )?;
        let neighbor = self.prepare_neighbor_rebind(
            old,
            peer,
            lineage.parents,
            identity,
            security,
            source,
            reference,
            adapter,
            lineage.cost,
            lineage.locator,
            now,
            true,
        )?;
        let overhead = 9 + 2 * self.control.config.width.bytes() + 32;
        let payload_cap = usize::from(neighbor.next.link.frame_mtu())
            .saturating_sub(overhead)
            .min(max_message_bytes);
        let mut slots = [None; E];
        let mut template = None;
        for (handle, _) in lineage.endpoints.into_iter().flatten() {
            let (slot, mut next, generation) = self.prepare_endpoint_rebind(
                handle,
                peer.session,
                peer.facts,
                peer.fingerprint,
                lineage.parents,
                identity,
                security,
                now,
            )?;
            next.negotiated_payload_cap = Some(payload_cap);
            let authorize = |direction| {
                security.authorize(Self::endpoint_access(&next, direction), next.facts)?;
                security.authorize(
                    Self::hop_request(&neighbor.next, next.policy.service, security, direction)?,
                    neighbor.next.peer.facts,
                )
            };
            let authorized = if let Some((inbound, outbound, bytes)) = channel_use(slot) {
                if usize::from(bytes) > next.payload_limit() {
                    return Err(Error::NoSpace);
                }
                if inbound {
                    authorize(AccessDirection::Inbound)
                } else {
                    Ok(())
                }
                .and_then(|()| {
                    if outbound {
                        authorize(AccessDirection::Outbound)
                    } else {
                        Ok(())
                    }
                })
            } else {
                authorize(AccessDirection::Inbound).or_else(|e| {
                    if e == Error::Access {
                        authorize(AccessDirection::Outbound)
                    } else {
                        Err(e)
                    }
                })
            };
            if authorized == Err(Error::Access) {
                *acl_blocked = Some(next.policy.service);
            }
            authorized?;
            slots[slot] = Some(generation);
            template = Some(next);
        }
        // All Services, the neighbor, and route history were read-only preflighted.
        match security.retire_fenced(lineage.peer.session) {
            Ok(()) | Err(Error::NotFound) => {}
            Err(error) => return Err(error),
        }
        let handle = self.publish_neighbor_rebind(&neighbor, now)?;
        let published = core::array::from_fn(|slot| {
            let (Some(generation), Some(mut next), Some(previous)) =
                (slots[slot], template, self.endpoints[slot])
            else {
                return None;
            };
            // The preflight above used the same parents, Binding, protection and Session
            // for every member. Only the immutable per-Service policy differs.
            next.policy = previous.policy;
            Some(self.publish_endpoint_rebind(slot, &next, generation))
        });
        Ok((handle, published))
    }
    #[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
    pub(crate) fn reserve_reauth_rx(
        &mut self,
        peer: Option<(super::LinkHandle, u32, Option<ucn_types::AddressWidth>)>,
    ) {
        self.reserved_rx_peer = peer;
        self.reserved_restart_rx = None;
    }

    #[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
    pub(crate) fn reserve_restart_reauth_rx(
        &mut self,
        link: super::LinkHandle,
        discriminator: u32,
        width: ucn_types::AddressWidth,
    ) {
        self.reserved_restart_rx = Some((link, discriminator, width));
        self.reserved_rx_peer = None;
    }

    #[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
    pub(crate) fn owns_restart_reauth_rx(
        &self,
        link: super::LinkHandle,
        locator: u32,
        width: ucn_types::AddressWidth,
    ) -> bool {
        self.reserved_restart_rx == Some((link, locator, width))
    }
    #[cfg(all(feature = "native-routed", feature = "peer-reauth"))]
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn native_retry_peer<
        const N: usize,
        const S: usize,
        const R: usize,
        const K: usize,
        const L: usize,
        const T: usize,
        const X: usize,
    >(
        &self,
        handle: RoutePeerHandle,
        identity: &IdentityOwner<'_, N>,
        security: &SecurityOwner<'_, S, R>,
        capability: &CapabilityOwner<K>,
        adapter: &AdapterOwner<'_, L, T, X, B>,
        now: u64,
    ) -> Result<JournalPeer> {
        self.control
            .peer_now(handle, identity, security, capability, adapter, now)
            .map(|peer| peer.peer)
    }
    /// Fence the actual Session and all local Origin/Hop roles without dropping holders.
    /// 围栏实际Session和本地全部Origin/Hop角色，不释放未知物理义务。
    /// # Errors
    /// Wrong handle/gate, callback reentry or a backwards clock rejects.
    pub fn fence_neighbor<const S: usize, const R: usize>(
        &mut self,
        handle: RoutePeerHandle,
        security: &mut SecurityOwner<'_, S, R>,
        now: u64,
    ) -> Result<()> {
        self.clock(now, true)?;
        if !core::ptr::eq(security.callback_gate(), self.control.gate) {
            return Err(Error::State);
        }
        let peer = self.control.peers[self.control.index(handle)?].ok_or(Error::NotFound)?;
        self.fence_session(peer.peer.session, security)?;
        Ok(())
    }

    /// Query this Root's actual Control/Data/App/RX-holder union, not global quiescence.
    /// 查询本Root的Control/Data/App/RX真实义务并集，不冒充全局静止。
    /// # Errors
    /// Foreign/stale handle or callback reentry rejects; an active neighbour is not drained.
    pub fn neighbor_is_drained(&self, handle: RoutePeerHandle) -> Result<bool> {
        if self.control.gate.is_active() {
            return Err(Error::State);
        }
        let peer = self.control.peers[self.control.index(handle)?].ok_or(Error::NotFound)?;
        Ok(peer.fenced && self.session_drained(peer.peer.session))
    }

    /// Adopt a real durable ACTIVE successor and its newly authenticated live Capability.
    /// 接纳真实耐久 ACTIVE 后继及其重新认证的 live Capability；最后一次性替换原槽。
    /// # Errors
    /// Missing fence/drain, old generation, changed Binding/policy, unconfirmed or stale
    /// Capability, profile/locator/MTU mismatch rejects without replacing the registration.
    #[allow(clippy::too_many_arguments)]
    pub fn rebind_neighbor<
        const N: usize,
        const S: usize,
        const R: usize,
        const K: usize,
        const L: usize,
        const T: usize,
        const X: usize,
    >(
        &mut self,
        old: RoutePeerHandle,
        peer: JournalPeer,
        parents: [BindingHandle; 2],
        identity: &IdentityOwner<'_, N>,
        security: &SecurityOwner<'_, S, R>,
        caps: &CapabilityOwner<K>,
        capability: PeerCapabilityRef,
        adapter: &AdapterOwner<'_, L, T, X, B>,
        cost: u32,
        locator: u32,
        now: u64,
    ) -> Result<RoutePeerHandle> {
        let plan = self.prepare_neighbor_rebind(
            old, peer, parents, identity, security, caps, capability, adapter, cost, locator, now,
            false,
        )?;
        self.publish_neighbor_rebind(&plan, now)
    }

    #[allow(clippy::too_many_arguments)]
    fn prepare_neighbor_rebind<
        const N: usize,
        const S: usize,
        const R: usize,
        const K: usize,
        const L: usize,
        const T: usize,
        const X: usize,
    >(
        &mut self,
        old: RoutePeerHandle,
        peer: JournalPeer,
        parents: [BindingHandle; 2],
        identity: &IdentityOwner<'_, N>,
        security: &SecurityOwner<'_, S, R>,
        caps: &CapabilityOwner<K>,
        capability: PeerCapabilityRef,
        adapter: &AdapterOwner<'_, L, T, X, B>,
        cost: u32,
        locator: u32,
        now: u64,
        native: bool,
    ) -> Result<NeighborRebind> {
        self.clock(now, false)?;
        let slot = self.control.index(old)?;
        let previous = self.control.peers[slot].ok_or(Error::NotFound)?;
        if !previous.fenced
            || !self.session_drained(previous.peer.session)
            || peer.session == previous.peer.session
            || peer.facts.local != previous.peer.facts.local
            || peer.facts.peer != previous.peer.facts.peer
            || peer.facts.policy_generation != previous.peer.facts.policy_generation
            || capability.session_generation <= previous.capability.peer_ref.session_generation
        {
            return Err(Error::State);
        }
        // A Service tombstone must not hide an undrained newer Origin lineage.
        // 防止同Peer另一Service墓碑掩盖较新Origin的未决义务。
        if self.endpoints.iter().flatten().any(|e| {
            e.facts.peer.principal == peer.facts.peer.principal
                && e.session != peer.session
                && (!e.fenced
                    || !self.session_drained(e.session)
                    || capability.session_generation <= e.session_generation.get())
        }) {
            return Err(Error::State);
        }
        let next = self.control.prepare_neighbor(
            peer,
            parents,
            identity,
            security,
            caps,
            capability,
            adapter,
            cost,
            locator,
            now,
            Some(slot),
            native,
        )?;
        let generation = self.control.generations[slot]
            .checked_add(1)
            .ok_or(Error::Exhausted)?;
        if !self.routes.peer_history_drained(previous.link) {
            return Err(Error::State);
        }
        Ok(NeighborRebind {
            handle: old,
            link: previous.link,
            next,
            generation,
        })
    }
    fn publish_neighbor_rebind(
        &mut self,
        plan: &NeighborRebind,
        now: u64,
    ) -> Result<RoutePeerHandle> {
        let NeighborRebind {
            handle: old,
            link,
            next,
            generation,
        } = *plan;
        let slot = old.slot;
        // All old physical obligations have retired. Old routes/receipts are not copied.
        // 旧物理义务全部退休；新登记不继承旧Route/Receipt/分片组装。
        self.routes.retire_peer_history(link)?;
        self.control.assemblies[slot] = super::super::Assembly::EMPTY;
        for receipt in &mut self.control.receipts {
            if receipt
                .is_some_and(|r| r.upstream == Some(old) || r.peer == old && r.upstream.is_none())
            {
                *receipt = None; // Metadata only; no physical holder is stored here.
            }
        }
        self.control.peers[slot] = Some(next);
        self.control.generations[slot] = generation;
        self.control.last_now = now;
        Ok(self.control.handle(slot))
    }
}
