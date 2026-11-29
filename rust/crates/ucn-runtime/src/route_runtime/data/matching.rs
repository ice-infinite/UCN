//! Exact Origin context for the optional Native type gate. Route/Hop state
//! belongs to the data plane, not to the matched schema.
use super::{
    AccessDirection, AdapterOwner, CapabilityOwner, DatagramEndpointHandle, DatagramTxHandle,
    Error, HopProfile, IdentityOwner, Result, RoutedNode, SecurityOwner, TrafficClass,
};
use crate::native_routed::MatchContext;
use ucn_native::Destination;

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
    fn match_job_handle(&self, slot: usize) -> DatagramTxHandle {
        DatagramTxHandle {
            owner: self.control.config.owner,
            slot,
            generation: self.jobs[slot].generation,
        }
    }
    pub(super) fn check_match_submit(
        &self,
        h: DatagramEndpointHandle,
        slot: usize,
        now: u64,
    ) -> Result<()> {
        let receipt = self.match_job_handle(slot);
        let mut private = false;
        for row in self.matches {
            let ctx = row.context.get().ok_or(Error::State)?;
            if ctx.control.slot() == h.slot() {
                private = true;
                if ctx.control == h && row.physical(receipt, now) {
                    return Ok(());
                }
            }
            if ctx.data.slot() == h.slot()
                && (ctx.data != h
                    || !row.admits(
                        true,
                        now,
                        self.jobs[slot].value.ok_or(Error::State)?.payload_bytes,
                    ))
            {
                return Err(Error::Access);
            }
        }
        if private { Err(Error::Access) } else { Ok(()) }
    }
    pub(crate) fn match_context<
        const N: usize,
        const S: usize,
        const R: usize,
        const K: usize,
        const L: usize,
        const T: usize,
        const X: usize,
    >(
        &self,
        data: DatagramEndpointHandle,
        control: DatagramEndpointHandle,
        cfg: crate::TypeMatchConfig,
        identity: &IdentityOwner<'_, N>,
        security: &SecurityOwner<'_, S, R>,
        caps: &CapabilityOwner<K>,
        adapter: &AdapterOwner<'_, L, T, X, B>,
        now: u64,
    ) -> Result<MatchContext> {
        let d = self.endpoint_now(data, identity, security, now)?;
        let c = self.endpoint_now(control, identity, security, now)?;
        if d.session != c.session
            || d.fingerprint != c.fingerprint
            || d.parents != c.parents
            || d.views != c.views
            || d.policy.service == c.policy.service
            || d.protection != c.protection
            || (c.policy.traffic_ceiling as u8) > (TrafficClass::Q2 as u8)
        {
            return Err(Error::Policy);
        }
        let direct = self.control.peers.iter().position(|p| {
            p.is_some_and(|p| {
                p.peer.session == d.session
                    && p.peer.facts.peer == d.facts.peer
                    && p.peer.facts.local == d.facts.local
            })
        });
        let session = security.session_get(d.session, d.facts)?;
        let bytes = 56usize.max(usize::from(cfg.descriptor.payload_bytes));
        let local_cap = caps.local().0.peer.max_message_class;
        if d.payload_limit() < usize::from(cfg.descriptor.payload_bytes)
            || c.payload_limit() < 56
            || usize::try_from(local_cap.max_bytes()).map_or(true, |max| max < bytes)
        {
            return Err(Error::Policy);
        }
        let mut expires = session
            .expires_at_us
            .min(identity.authority_view(now)?.deadline())
            .min(d.views[0].local_deadline_us())
            .min(d.views[1].local_deadline_us());
        let hop = if let Some(slot) = direct {
            let peer = self.control.peer_now(
                self.control.handle(slot),
                identity,
                security,
                caps,
                adapter,
                now,
            )?;
            let cap = peer
                .capability
                .record
                .peer
                .max_message_class
                .min(local_cap)
                .max_bytes();
            if session.hop_profile != HopProfile::H1
                || cap < u32::try_from(bytes).map_err(|_| Error::Config)?
                || usize::from(peer.link.frame_mtu())
                    < bytes + 41 + 2 * self.control.config.width.bytes()
                || self.config.required_capability_bits & !peer.link.capability_bits() != 0
            {
                return Err(Error::Policy);
            }
            expires = expires
                .min(peer.capability.capability_deadline_us)
                .min(peer.capability.discovery_deadline_us);
            Some(peer)
        } else {
            // The trusted endpoint's payload policy is the end-to-end budget
            // for an independent Origin. A relay's T class is not its proof.
            None
        };
        for (e, dir) in [
            (&c, Some(AccessDirection::Inbound)),
            (&c, Some(AccessDirection::Outbound)),
            (&d, cfg.transmit.then_some(AccessDirection::Outbound)),
            (&d, cfg.receive.then_some(AccessDirection::Inbound)),
        ] {
            if let Some(dir) = dir {
                security.authorize(Self::endpoint_access(e, dir), e.facts)?;
                if let Some(peer) = &hop {
                    security.authorize(
                        Self::hop_request(peer, e.policy.service, security, dir)?,
                        peer.peer.facts,
                    )?;
                }
            }
        }
        Ok(MatchContext {
            data,
            control,
            service: d.policy.service,
            private: c.policy.service,
            peer: Destination {
                address: d.facts.peer.address,
                binding: d.facts.peer.generation,
            },
            generation: d.session_generation.get(),
            expires,
        })
    }

    pub(super) fn match_route_payload(
        &self,
        h: DatagramEndpointHandle,
        slot: usize,
        bytes: usize,
    ) -> usize {
        let attempt = self.match_job_handle(slot);
        self.matches
            .iter()
            .find_map(|row| row.control_payload_budget(h, attempt))
            .map_or(bytes, |payload| payload.max(bytes))
    }
}
