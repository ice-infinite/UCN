//! Dedicated signed-control carrier; separate from both Native delivery and Origin keys.

use super::{
    AccessDirection, AdapterOwner, AuthorityEpoch, Binding, BindingHandle, BindingView,
    CapabilityOwner, CommonHeader, CryptoProvider, DataJob, DatagramOutcome, DatagramTxHandle,
    DeliveryGuarantee, Error, HeaderContract, IdentityOwner, InteractionRole, NodeAddress,
    OriginSecurity, PayloadKind, Result, RouteDomain, RoutedCounterBank, RoutedNode, SecurityOwner,
    SecurityPacketWorkspace, ServiceId, SessionHandle, TrafficClass,
};
use ucn_security::{
    ORIGIN_REAUTH_FIRST_OPCODE, ORIGIN_REAUTH_FRAGMENT_BYTES, OriginReauthFragment,
    decode_origin_reauth_fragment, decode_origin_reauth_recovery_fragment,
    encode_origin_reauth_fragment, encode_origin_reauth_recovery_fragment,
};

#[derive(Clone, Copy)]
pub(crate) struct OriginControlParents {
    handles: [BindingHandle; 2],
    views: [BindingView; 2],
    authority: AuthorityEpoch,
    authority_deadline: u64,
}
impl OriginControlParents {
    pub(crate) fn deadline(&self) -> u64 {
        self.authority_deadline
            .min(self.views[0].local_deadline_us())
            .min(self.views[1].local_deadline_us())
    }
    pub(crate) const fn authority_epoch(&self) -> AuthorityEpoch {
        self.authority
    }
    pub(crate) fn check<const N: usize>(
        &self,
        identity: &IdentityOwner<'_, N>,
        now: u64,
    ) -> Result<()> {
        let authority = identity.authority_view(now)?;
        if authority.epoch() != self.authority
            || authority.deadline() != self.authority_deadline
            || [
                identity.binding_get(self.handles[0], now)?,
                identity.binding_get(self.handles[1], now)?,
            ] != self.views
        {
            return Err(Error::Security);
        }
        Ok(())
    }
}

pub(super) struct OriginControlTransmit {
    pub(super) handle: DatagramTxHandle,
    pub(super) parents: OriginControlParents,
}

/// Explicit product decision for this private control channel; never negotiated.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum RoutedOriginControlPolicy {
    /// Allow signed-but-visible controls between the exact configured Bindings.
    AllowSignedPlaintext,
    /// No version-one carrier is supported; reject configuration.
    RequireConfidentiality,
}

/// Fixed private C1/O0/H1 control path, registered separately from any app Service.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct RoutedOriginControlRoute {
    /// Private control Service configured on all participants.
    pub service: ServiceId,
    /// Exact ordered [initiator, responder] Bindings, including both principals.
    pub pair: [Binding; 2],
    /// Explicit local policy for the signed-only control channel.
    pub policy: RoutedOriginControlPolicy,
}
impl RoutedOriginControlRoute {
    fn direction(self, opcode: u16) -> Result<[Binding; 2]> {
        match opcode.checked_sub(ORIGIN_REAUTH_FIRST_OPCODE) {
            Some(0 | 2) => Ok(self.pair),
            Some(1 | 3) => Ok([self.pair[1], self.pair[0]]),
            _ => Err(Error::Unsupported),
        }
    }
}

pub(crate) struct OriginControlInbound {
    pub(crate) source: Binding,
    pub(crate) destination: Binding,
    pub(crate) deadline: u64,
    bytes: [u8; ORIGIN_REAUTH_FRAGMENT_BYTES],
    len: usize,
}
impl OriginControlInbound {
    pub(super) fn new(
        source: Binding,
        destination: Binding,
        payload: &[u8],
        deadline: u64,
    ) -> Result<Self> {
        let mut result = Self {
            source,
            destination,
            deadline,
            bytes: [0; ORIGIN_REAUTH_FRAGMENT_BYTES],
            len: payload.len(),
        };
        result
            .bytes
            .get_mut(..payload.len())
            .ok_or(Error::NoSpace)?
            .copy_from_slice(payload);
        Ok(result)
    }

    pub(crate) fn decode(&self) -> Result<OriginReauthFragment<'_>> {
        Self::decode_payload(&self.bytes[..self.len])
    }
    pub(super) fn decode_payload(bytes: &[u8]) -> Result<OriginReauthFragment<'_>> {
        // Wire envelope is unchanged. The endpoint selects one exact configured
        // mode and proof length before it mutates its reassembly slot.
        decode_origin_reauth_fragment(bytes)
            .or_else(|_| decode_origin_reauth_recovery_fragment(bytes))
    }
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
    /// Register one immutable private control path. This does not install an Origin session.
    /// # Errors
    /// No room for the largest control fragment, overlapping service, invalid Bindings,
    /// requirement for confidentiality or live mutation is rejected without replacement.
    pub fn register_origin_reauth_route(&mut self, rule: RoutedOriginControlRoute) -> Result<()> {
        let width = self.control.config.width;
        if self.stopped || self.control.gate.is_active() || self.origin_control.is_some() {
            return Err(Error::State);
        }
        if rule.policy != RoutedOriginControlPolicy::AllowSignedPlaintext
            || B < 9 + 2 * width.bytes() + 84 + 16
            || rule.service == self.control.config.service
            || self
                .endpoints
                .iter()
                .flatten()
                .any(|e| e.policy.service == rule.service)
            || rule.pair[0].address == rule.pair[1].address
            || rule.pair[0].principal == rule.pair[1].principal
            || rule.pair.iter().any(|binding| {
                binding.generation.is_unbound()
                    || binding.principal == [0; 16]
                    || binding.principal == [255; 16]
                    || NodeAddress::new(binding.address.get(), width).is_err()
            })
        {
            return Err(Error::Policy);
        }
        let local = self.routes.config().local;
        if rule
            .pair
            .iter()
            .any(|candidate| candidate.address == local.address && *candidate != local)
        {
            return Err(Error::Security);
        }
        self.origin_control = Some(rule);
        Ok(())
    }

    pub(crate) const fn registered_origin_reauth_route(&self) -> Option<RoutedOriginControlRoute> {
        self.origin_control
    }

    pub(crate) fn capture_origin_control_parents<const N: usize>(
        &self,
        session: SessionHandle,
        identity: &IdentityOwner<'_, N>,
        now: u64,
    ) -> Result<OriginControlParents> {
        let _ = self.routed_origin_parents(session, identity, now)?;
        let e = self
            .endpoints
            .iter()
            .flatten()
            .find(|e| e.session == session)
            .ok_or(Error::NotFound)?;
        let a = identity.authority_view(now)?;
        Ok(OriginControlParents {
            handles: e.parents,
            views: e.views,
            authority: e.authority,
            authority_deadline: a.deadline(),
        })
    }

    pub(crate) fn capture_cold_origin_control_parents<const N: usize>(
        &self,
        handles: [BindingHandle; 2],
        identity: &IdentityOwner<'_, N>,
        now: u64,
    ) -> Result<OriginControlParents> {
        let route = self.origin_control.ok_or(Error::Policy)?;
        let a = identity.authority_view(now)?;
        let views = [
            identity.binding_get(handles[0], now)?,
            identity.binding_get(handles[1], now)?,
        ];
        if self.stopped
            || self.control.gate.is_active()
            || !core::ptr::eq(identity.callback_gate(), self.control.gate)
            || self.routes.config().local != route.pair[0]
            || a.epoch().realm != self.control.config.realm
            || self
                .endpoints
                .iter()
                .flatten()
                .any(|e| e.facts.peer.principal == route.pair[1].principal)
            || views.iter().zip(route.pair).any(|(v, expected)| {
                let actual = v.certificate().binding;
                actual.realm != self.control.config.realm
                    || actual.address_width != self.control.config.width
                    || actual.address != expected.address
                    || actual.generation != expected.generation
                    || actual.principal.bytes() != expected.principal
            })
        {
            return Err(Error::Security);
        }
        Ok(OriginControlParents {
            handles,
            views,
            authority: a.epoch(),
            authority_deadline: a.deadline(),
        })
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn cold_origin_carrier_ready<
        const N: usize,
        const S: usize,
        const R: usize,
        const K: usize,
        const L: usize,
        const T: usize,
        const X: usize,
    >(
        &self,
        required: Option<super::RoutedColdH1Permit>,
        identity: &IdentityOwner<'_, N>,
        security: &SecurityOwner<'_, S, R>,
        caps: &CapabilityOwner<K>,
        adapter: &AdapterOwner<'_, L, T, X, B>,
        now: u64,
    ) -> Result<()> {
        if !core::ptr::eq(security.callback_gate(), self.control.gate)
            || !self.control.peers.iter().enumerate().any(|(i, p)| {
                p.is_some_and(|p| {
                    !p.fenced
                        && required.is_none_or(|proof| {
                            self.control.handle(i) == proof.handle
                                && p.peer.session == proof.current.session
                                && p.peer.link == proof.current.link
                                && p.peer.facts.peer == proof.current.facts.peer
                                && p.parents == proof.parents
                        })
                        && self
                            .control
                            .peer_now(
                                self.control.handle(i),
                                identity,
                                security,
                                caps,
                                adapter,
                                now,
                            )
                            .is_ok()
                })
            })
        {
            return Err(Error::Security);
        }
        Ok(())
    }

    pub(super) fn origin_control_packet(
        &self,
        header: CommonHeader,
        source: NodeAddress,
        destination: NodeAddress,
        service: ServiceId,
        bytes: &[u8],
    ) -> Result<Option<(u16, [Binding; 2])>> {
        if header.payload_kind != PayloadKind::Control {
            if self
                .origin_control
                .is_some_and(|rule| rule.service == service)
            {
                return Err(Error::Policy);
            }
            return Ok(None);
        }
        let rule = self
            .origin_control
            .filter(|rule| rule.service == service)
            .ok_or(Error::Access)?;
        let ptr = 9 + 2 * self.control.config.width.bytes();
        let opcode = u16::from_be_bytes(
            bytes
                .get(ptr..ptr + 2)
                .ok_or(Error::Malformed)?
                .try_into()
                .map_err(|_| Error::Malformed)?,
        );
        let pair = rule.direction(opcode)?;
        if [pair[0].address, pair[1].address] != [source, destination] {
            return Err(Error::Access);
        }
        Ok(Some((opcode, pair)))
    }

    pub(crate) fn take_origin_reauth_fragment(&mut self) -> Option<OriginControlInbound> {
        self.origin_control_inbound.take()
    }

    pub(crate) fn retire_origin_reauth_fragment(&mut self) -> Result<Option<DatagramOutcome>> {
        let h = self
            .origin_control_transmit
            .as_ref()
            .ok_or(Error::NotFound)?
            .handle;
        let view = self.query(h)?;
        if view.physical_pending || view.outcome.is_none() {
            return Ok(None);
        }
        self.forget(h)?;
        self.origin_control_transmit = None;
        Ok(view.outcome)
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn send_origin_reauth_fragment<
        const N: usize,
        const S: usize,
        const R: usize,
        const K: usize,
        const L: usize,
        const T: usize,
        const X: usize,
        const W: usize,
    >(
        &mut self,
        parents: &OriginControlParents,
        fragment: OriginReauthFragment<'_>,
        identity: &IdentityOwner<'_, N>,
        security: &mut SecurityOwner<'_, S, R>,
        caps: &CapabilityOwner<K>,
        adapter: &AdapterOwner<'_, L, T, X, B>,
        crypto: &mut impl CryptoProvider,
        counters: &mut impl RoutedCounterBank,
        scratch: &mut SecurityPacketWorkspace<W>,
        deadline: u64,
        now: u64,
    ) -> Result<()> {
        self.clock(now, false)?;
        parents.check(identity, now)?;
        if self.origin_control_transmit.is_some() || now >= deadline {
            return Err(Error::State);
        }
        let rule = self.origin_control.ok_or(Error::Policy)?;
        let opcode = ORIGIN_REAUTH_FIRST_OPCODE + u16::from(fragment.stage);
        let [sender, receiver] = rule.direction(opcode)?;
        if sender != self.routes.config().local {
            return Err(Error::Access);
        }
        let w = self.control.config.width.bytes();
        let prefix = 9 + 2 * w;
        let maximum = prefix + 2 + ORIGIN_REAUTH_FRAGMENT_BYTES + 16;
        let domain = RouteDomain {
            realm: self.control.config.realm,
            origin: sender,
            origin_session_generation: self.routes.config().local_session_generation,
            destination: receiver,
        };
        let route = self.route(domain, now).ok().filter(|route| {
            usize::from(route.path_frame_mtu()) >= maximum
                && self
                    .control
                    .receipts
                    .iter()
                    .flatten()
                    .any(|r| !r.failed && r.local == *route)
        });
        let Some(route) = route else {
            match self.control.discover(
                &mut self.routes,
                identity,
                security,
                caps,
                adapter,
                receiver.address,
                self.config.required_capability_bits,
                u16::try_from(maximum).map_err(|_| Error::NoSpace)?,
                now,
            ) {
                Ok(_) | Err(Error::NoSpace | Error::State | Error::NotFound | Error::Timeout) => {
                    return Err(Error::NotFound);
                }
                Err(e) => return Err(e),
            }
        };
        let outgoing = self.current_route(route, now)?;
        let out = self
            .control
            .peer_now(outgoing, identity, security, caps, adapter, now)?;
        if usize::from(out.link.frame_mtu()) < maximum {
            return Err(Error::NoSpace);
        }
        let slot = self
            .jobs
            .iter()
            .position(|slot| slot.value.is_none())
            .ok_or(Error::NoSpace)?;
        let generation = self.jobs[slot]
            .generation
            .checked_add(1)
            .ok_or(Error::Exhausted)?;
        let sequence = self
            .origin_control_sequence
            .checked_add(1)
            .ok_or(Error::Exhausted)?;
        CommonHeader {
            contract: HeaderContract::C1,
            traffic_class: TrafficClass::Q2,
            delivery: DeliveryGuarantee::BestEffort,
            interaction: if fragment.stage & 1 == 0 {
                InteractionRole::Request
            } else {
                InteractionRole::Result
            },
            payload_kind: PayloadKind::Control,
            origin_security: OriginSecurity::O0,
            hop_limit: self.config.max_hops,
        }
        .encode(&mut self.prepared);
        self.prepared[3..3 + w].copy_from_slice(&sender.address.get().to_be_bytes()[4 - w..]);
        self.prepared[3 + w..3 + 2 * w]
            .copy_from_slice(&receiver.address.get().to_be_bytes()[4 - w..]);
        self.prepared[prefix - 6..prefix - 4].copy_from_slice(&rule.service.get().to_be_bytes());
        self.prepared[prefix - 4..prefix].copy_from_slice(&sequence.to_be_bytes());
        self.prepared[prefix..prefix + 2].copy_from_slice(&opcode.to_be_bytes());
        let payload = &mut self.prepared[prefix + 2..];
        let n = encode_origin_reauth_fragment(fragment, payload)
            .or_else(|_| encode_origin_reauth_recovery_fragment(fragment, payload))?;
        let access = Self::hop_request_for(
            &out,
            rule.service,
            opcode,
            security,
            AccessDirection::Outbound,
        )?;
        let (_, hop) = counters.counters(out.peer.session)?;
        let length = security.wrap_c1_origin_reauth_hop(
            crypto,
            out.peer.session,
            out.peer.facts,
            access,
            &self.prepared[..prefix + 2 + n],
            hop,
            scratch,
            &mut self.jobs[slot].bytes,
        )?;
        self.origin_control_sequence = sequence;
        self.jobs[slot].generation = generation;
        self.jobs[slot].value = Some(DataJob {
            endpoint: None,
            tracked: true,
            traffic: TrafficClass::Q2,
            route: Some(route),
            peer: Some(outgoing),
            payload_bytes: 0,
            frame_bytes: length,
            deadline: deadline.min(route.expires_at_us()),
            due: now,
            attempts: 0,
            token: None,
            outcome: None,
        });
        self.origin_control_transmit = Some(OriginControlTransmit {
            parents: *parents,
            handle: DatagramTxHandle {
                owner: self.control.config.owner,
                slot,
                generation,
            },
        });
        Ok(())
    }
}
