//! Fixed-registry handoff for an Origin with no registered Hop role.
use super::{DatagramEndpointHandle, Result, RoutedNode, SecurityOwner, SessionHandle};
use crate::route_runtime::data::Endpoint;
use ucn_identity::IdentityOwner;
use ucn_security::{AccessDirection, Binding};
use ucn_types::{Error, HeaderContract, ServiceId};
use ucn_wire::CommonHeader;

pub(crate) struct NativeOriginLineage<const E: usize> {
    pub peer: Binding,
    pub endpoints: [Option<(DatagramEndpointHandle, ServiceId)>; E],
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
    #[cfg(feature = "peer-reauth")]
    pub(crate) fn check_origin_payload_room(
        &self,
        handle: DatagramEndpointHandle,
        bytes: u16,
    ) -> Result<()> {
        let slot = self.endpoint_index(handle)?;
        if self.endpoints[slot].ok_or(Error::State)?.payload_limit() < usize::from(bytes) {
            return Err(Error::NoSpace);
        }
        Ok(())
    }

    #[cfg(feature = "peer-reauth")]
    pub(crate) fn routed_origin_parents<const N: usize>(
        &self,
        session: SessionHandle,
        identity: &IdentityOwner<'_, N>,
        now: u64,
    ) -> Result<(super::CurrentFacts, u64)> {
        let old = self.independent_origin(session)?;
        let authority = identity.authority_view(now)?;
        let left = identity.binding_get(old.parents[0], now)?;
        let right = identity.binding_get(old.parents[1], now)?;
        if authority.epoch() != old.authority || [left, right] != old.views {
            return Err(Error::Security);
        }
        let end = authority
            .deadline()
            .min(left.local_deadline_us())
            .min(right.local_deadline_us());
        Ok((
            super::CurrentFacts {
                now_us: now,
                ..old.facts
            },
            end,
        ))
    }

    fn independent_origin(&self, session: SessionHandle) -> Result<Endpoint> {
        if self.stopped || self.control.gate.is_active() {
            return Err(Error::State);
        }
        let same_peer =
            |a: Binding, b: Binding| a.address == b.address || a.principal == b.principal;
        let old = self
            .endpoints
            .iter()
            .flatten()
            .find(|entry| entry.session == session)
            .copied();
        if self.control.peers.iter().flatten().any(|adjacent| {
            // Activating a new Session fences older Sessions of the *principal*, not
            // only the exact predecessor handle; the Hop would be affected either way.
            adjacent.peer.session == session
                || old.is_some_and(|e| same_peer(e.facts.peer, adjacent.peer.facts.peer))
        }) {
            return Err(Error::State);
        }
        let old = old.ok_or(Error::NotFound)?;
        if self
            .endpoints
            .iter()
            .flatten()
            .any(|e| e.session != session && same_peer(e.facts.peer, old.facts.peer))
        {
            return Err(Error::State); // Never adopt through an already split lineage.
        }
        Ok(old)
    }

    pub(crate) fn native_origin_lineage(
        &self,
        session: SessionHandle,
    ) -> Result<NativeOriginLineage<E>> {
        let old = self.independent_origin(session)?;
        Ok(NativeOriginLineage {
            peer: old.facts.peer,
            endpoints: core::array::from_fn(|slot| {
                self.endpoints[slot]
                    .filter(|entry| entry.session == session)
                    .map(|entry| {
                        (
                            DatagramEndpointHandle {
                                owner: self.control.config.owner,
                                slot,
                                generation: self.endpoint_generations[slot],
                            },
                            entry.policy.service,
                        )
                    })
            }),
        })
    }

    pub(crate) fn independent_origin_drained(&self, session: SessionHandle) -> Result<bool> {
        let old = self.independent_origin(session)?;
        Ok(self
            .endpoints
            .iter()
            .flatten()
            .all(|e| e.session != session || e.fenced)
            && self.session_drained(session)
            && !self.pending_rx.is_some_and(|claim| {
                // The retained claim is identified by a local C1 Origin, not the
                // relay's immediate-carrier Session. Raw bytes are selection only.
                let width = self.control.config.width.bytes();
                let bytes = &self.raw[..claim.frame_bytes];
                let address = |offset| {
                    bytes
                        .get(offset..offset + width)
                        .map(|raw| raw.iter().fold(0u32, |v, b| (v << 8) | u32::from(*b)))
                };
                CommonHeader::decode(bytes).is_ok_and(|h| h.contract == HeaderContract::C1)
                    && address(3) == Some(old.facts.peer.address.get())
                    && address(3 + width) == Some(old.facts.local.address.get())
            }))
    }

    pub(crate) fn rebind_native_origin<const N: usize, const S: usize, const R: usize>(
        &mut self,
        previous: SessionHandle,
        successor: SessionHandle,
        identity: &IdentityOwner<'_, N>,
        security: &mut SecurityOwner<'_, S, R>,
        needed: impl Fn(usize) -> Option<(bool, bool, u16)>,
        now: u64,
    ) -> Result<[Option<DatagramEndpointHandle>; E]> {
        self.clock(now, false)?;
        if previous == successor
            || !self.independent_origin_drained(previous)?
            || self
                .control
                .peers
                .iter()
                .flatten()
                .any(|p| p.peer.session == successor)
            || self
                .endpoints
                .iter()
                .flatten()
                .any(|e| e.session == successor)
        {
            return Err(Error::State);
        }
        let old = self.independent_origin(previous)?;
        let mut facts = old.facts;
        facts.now_us = now;
        let fingerprint = security.context_fingerprints(successor, facts)?.0;
        let key_generations = [
            security.outbound_key_generation(successor, facts)?,
            security.inbound_key_generation(successor, facts)?,
        ];
        let mut generations = [None; E];
        let mut session_generation = old.session_generation;
        for (slot, current) in self.endpoints.iter().enumerate() {
            let Some(current) = current.filter(|e| e.session == previous) else {
                continue;
            };
            if fingerprint == current.fingerprint
                || key_generations
                    .into_iter()
                    .zip(current.origin_key_generations)
                    .any(|(next, old)| next <= old)
            {
                return Err(Error::Replay);
            }
            let handle = DatagramEndpointHandle {
                owner: self.control.config.owner,
                slot,
                generation: self.endpoint_generations[slot],
            };
            let (_, mut next, generation) = self.prepare_endpoint_rebind(
                handle,
                successor,
                facts,
                fingerprint,
                current.parents,
                identity,
                security,
                now,
            )?;
            if next.authority != current.authority
                || next.views != current.views
                || next.hop_profile != current.hop_profile
            {
                return Err(Error::Security);
            }
            next.negotiated_payload_cap = current.negotiated_payload_cap;
            let authorize = |dir| security.authorize(Self::endpoint_access(&next, dir), next.facts);
            if let Some((inbound, outbound, bytes)) = needed(slot) {
                if usize::from(bytes) > next.payload_limit() {
                    return Err(Error::NoSpace);
                }
                if inbound {
                    authorize(AccessDirection::Inbound)?;
                }
                if outbound {
                    authorize(AccessDirection::Outbound)?;
                }
            } else {
                authorize(AccessDirection::Inbound).or_else(|error| {
                    if error == Error::Access {
                        authorize(AccessDirection::Outbound)
                    } else {
                        Err(error)
                    }
                })?;
            }
            session_generation = next.session_generation;
            generations[slot] = Some(generation);
        }

        // No callbacks and no fallible writes after the complete group preflight.
        match security.retire_fenced(previous) {
            Ok(()) | Err(Error::NotFound) => {}
            Err(error) => return Err(error),
        }
        Ok(core::array::from_fn(|slot| {
            let mut next = self.endpoints[slot]?;
            let generation = generations[slot]?;
            next.session = successor;
            next.facts = facts;
            next.fingerprint = fingerprint;
            next.origin_key_generations = key_generations;
            next.session_generation = session_generation;
            next.fenced = false;
            Some(self.publish_endpoint_rebind(slot, &next, generation))
        }))
    }
}
