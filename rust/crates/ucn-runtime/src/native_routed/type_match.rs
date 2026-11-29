//! Authenticated typed matching. No state can be allocated or evicted by wire traffic.
use crate::{DatagramEndpointHandle, DatagramTxHandle};
use core::cell::{Cell, RefCell};
use ucn_native::{Destination, PublicationGate};
use ucn_types::{Error, Result, ServiceId, TrafficClass};

/// Product-supplied descriptor of one generated message definition.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct TypeDescriptor {
    /// Stable schema identifier.
    pub schema_id: u32,
    /// Exact schema version.
    pub revision: u16,
    /// Exact encoded business size.
    pub payload_bytes: u16,
    /// Complete binary SHA-256 of the generated canonical definition.
    pub fingerprint: [u8; 32],
}
impl TypeDescriptor {
    fn valid(self) -> bool {
        self.schema_id != 0 && self.revision != 0 && (1..=64).contains(&self.payload_bytes)
    }
}
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum Kind {
    Request = 1,
    Confirm = 2,
    Reject = 3,
}
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
struct Body {
    kind: Kind,
    data_service: u16,
    generation: u32,
    transaction: u64,
    desc: TypeDescriptor,
}
impl Body {
    fn encode(self) -> [u8; 56] {
        let mut b = [0; 56];
        b[0] = 1;
        b[1] = self.kind as u8;
        b[2..4].copy_from_slice(&self.data_service.to_be_bytes());
        b[4..8].copy_from_slice(&self.desc.schema_id.to_be_bytes());
        b[8..10].copy_from_slice(&self.desc.revision.to_be_bytes());
        b[10..12].copy_from_slice(&self.desc.payload_bytes.to_be_bytes());
        b[12..16].copy_from_slice(&self.generation.to_be_bytes());
        b[16..24].copy_from_slice(&self.transaction.to_be_bytes());
        b[24..].copy_from_slice(&self.desc.fingerprint);
        b
    }
    fn decode(b: &[u8]) -> Option<Self> {
        let b: &[u8; 56] = b.try_into().ok()?;
        if b[0] != 1 {
            return None;
        }
        let kind = match b[1] {
            1 => Kind::Request,
            2 => Kind::Confirm,
            3 => Kind::Reject,
            _ => return None,
        };
        let data_service = u16::from_be_bytes(b[2..4].try_into().ok()?);
        let desc = TypeDescriptor {
            schema_id: u32::from_be_bytes(b[4..8].try_into().ok()?),
            revision: u16::from_be_bytes(b[8..10].try_into().ok()?),
            payload_bytes: u16::from_be_bytes(b[10..12].try_into().ok()?),
            fingerprint: b[24..].try_into().ok()?,
        };
        let generation = u32::from_be_bytes(b[12..16].try_into().ok()?);
        let transaction = u64::from_be_bytes(b[16..24].try_into().ok()?);
        (desc.valid()
            && data_service != 0
            && data_service != u16::MAX
            && generation != 0
            && transaction != 0)
            .then_some(Self {
                kind,
                data_service,
                generation,
                transaction,
                desc,
            })
    }
}
/// Fixed trusted relation; both endpoint handles are resolved against actual owners.
#[derive(Clone, Copy)]
pub struct TypeMatchConfig {
    /// Ordinary typed data endpoint.
    pub data: DatagramEndpointHandle,
    /// Private bidirectional control endpoint.
    pub control: DatagramEndpointHandle,
    /// Local generated type.
    pub descriptor: TypeDescriptor,
    /// Negotiate permission to publish to this peer.
    pub transmit: bool,
    /// Negotiate permission to receive from this peer.
    pub receive: bool,
    /// Nonzero local request transaction identifier, scoped by the durable session.
    pub transaction_id: u64,
    /// Maximum logical submissions per direction per context.
    pub attempts: u16,
    /// Minimum local interval between logical submissions.
    pub retry_us: u64,
    /// Local half-open control transaction lifetime.
    pub timeout_us: u64,
}
#[derive(Clone, Copy, Eq, PartialEq)]
enum Phase {
    Idle,
    Wait,
    Open,
    Closed,
}
struct Direction {
    phase: Phase,
    body: Option<Body>,
    expires: u64,
    deadline: u64,
    due: u64,
    remaining: u16,
    pending: bool,
    submitted: bool,
    holder: Option<DatagramTxHandle>,
}
impl Direction {
    const fn new() -> Self {
        Self {
            phase: Phase::Idle,
            body: None,
            expires: 0,
            deadline: 0,
            due: 0,
            remaining: 0,
            pending: false,
            submitted: false,
            holder: None,
        }
    }
    fn close(&mut self) {
        self.phase = Phase::Closed;
        self.pending = false;
        self.deadline = 0;
    }
    fn limit(&mut self, expires: u64) {
        self.expires = self.expires.min(expires);
        self.deadline = self.deadline.min(expires);
    }
    fn start(&mut self, body: Body, now: u64, expires: u64, timeout: u64, attempts: u16) {
        if self.phase != Phase::Idle {
            return;
        }
        let Some(deadline) = now
            .checked_add(timeout)
            .map(|d| d.min(expires))
            .filter(|d| *d > now)
        else {
            self.close();
            return;
        };
        self.phase = Phase::Wait;
        self.deadline = deadline;
        self.expires = expires;
        self.due = now;
        self.body = Some(body);
        self.pending = true;
        self.remaining = attempts;
    }
    fn open(&self, now: u64) -> bool {
        self.phase == Phase::Open && now < self.expires
    }
    fn admits(&self, now: u64, expected: u16, actual: usize) -> bool {
        self.open(now) && actual == usize::from(expected)
    }
    fn request(
        &mut self,
        req: Body,
        local: TypeDescriptor,
        now: u64,
        expires: u64,
        timeout: u64,
        attempts: u16,
    ) {
        let ok = req.desc == local;
        let response = if ok {
            Body {
                kind: Kind::Confirm,
                desc: local,
                ..req
            }
        } else {
            Body {
                kind: Kind::Reject,
                ..req
            }
        };
        if self.phase == Phase::Idle {
            self.start(
                response,
                now,
                expires,
                timeout,
                if ok { attempts } else { 1 },
            );
            if self.phase == Phase::Wait {
                self.phase = if ok { Phase::Open } else { Phase::Closed };
            }
        } else if self.open(now) && now < self.deadline && self.body == Some(response) {
            self.pending = true;
        }
    }
    fn reply(&mut self, msg: Body, now: u64) {
        if self.phase == Phase::Wait
            && self.submitted
            && now < self.deadline
            && self.body
                == Some(Body {
                    kind: Kind::Request,
                    ..msg
                })
        {
            self.phase = if msg.kind == Kind::Confirm {
                Phase::Open
            } else {
                Phase::Closed
            };
            self.pending = false;
        }
    }
}
#[derive(Clone, Copy)]
pub(crate) struct MatchContext {
    pub(crate) data: DatagramEndpointHandle,
    pub(crate) control: DatagramEndpointHandle,
    pub(crate) service: ServiceId,
    pub(crate) private: ServiceId,
    pub(crate) peer: Destination,
    pub(crate) generation: u32,
    pub(crate) expires: u64,
}
/// Fixed caller-owned RAM for a pair of directed relations. No heap or global registry.
pub struct TypeMatchStorage {
    pub(super) config: TypeMatchConfig,
    pub(crate) context: Cell<Option<MatchContext>>,
    tx: RefCell<Direction>,
    rx: RefCell<Direction>,
    group: Cell<Option<&'static [Self]>>,
}
impl TypeMatchStorage {
    pub(crate) fn control_payload_budget(
        &self,
        h: DatagramEndpointHandle,
        attempt: DatagramTxHandle,
    ) -> Option<usize> {
        (self.context.get()?.control == h
            && (self.tx.borrow().holder == Some(attempt)
                || self.rx.borrow().holder == Some(attempt)))
        .then_some(usize::from(self.config.descriptor.payload_bytes))
    }
    /// Construct a pristine caller-owned slot. Actual authentication is checked at attachment.
    #[must_use]
    pub const fn new(config: TypeMatchConfig) -> Self {
        Self {
            config,
            context: Cell::new(None),
            tx: RefCell::new(Direction::new()),
            rx: RefCell::new(Direction::new()),
            group: Cell::new(None),
        }
    }
    pub(crate) fn tx_open(&self, now: u64) -> bool {
        self.tx.borrow().open(now)
    }
    pub(crate) fn admits(&self, outbound: bool, now: u64, bytes: usize) -> bool {
        let lane = if outbound {
            self.tx.borrow()
        } else {
            self.rx.borrow()
        };
        lane.admits(now, self.config.descriptor.payload_bytes, bytes)
    }
    pub(crate) fn accept(&self, traffic: TrafficClass, bytes: &[u8], now: u64) {
        let Some(ctx) = self.context.get() else {
            return;
        };
        let Some(msg) = Body::decode(bytes) else {
            return;
        };
        if traffic != TrafficClass::Q2
            || msg.generation != ctx.generation
            || msg.data_service != ctx.service.get()
            || now >= ctx.expires
        {
            return;
        }
        match msg.kind {
            Kind::Request if self.config.receive => self.rx.borrow_mut().request(
                msg,
                self.config.descriptor,
                now,
                ctx.expires,
                self.config.timeout_us,
                self.config.attempts,
            ),
            Kind::Confirm | Kind::Reject if self.config.transmit => {
                self.tx.borrow_mut().reply(msg, now);
            }
            _ => {}
        }
    }
    pub(crate) fn physical(&self, handle: DatagramTxHandle, now: u64) -> bool {
        [&self.tx, &self.rx].iter().any(|lane| {
            let lane = lane.borrow();
            lane.holder == Some(handle)
                && now < lane.deadline
                && lane
                    .body
                    .is_some_and(|b| b.kind != Kind::Request || lane.phase == Phase::Wait)
        })
    }
    pub(crate) fn submitted(&self, handle: DatagramTxHandle) {
        let mut tx = self.tx.borrow_mut();
        if tx.holder == Some(handle) {
            tx.submitted = true;
        }
    }
    pub(super) fn fence(&self) {
        self.tx.borrow_mut().close();
        self.rx.borrow_mut().close();
    }
    pub(super) fn handoff_quiescent(&self) -> bool {
        [&self.tx, &self.rx].iter().all(|lane| {
            let lane = lane.borrow();
            lane.phase == Phase::Closed && !lane.pending && lane.holder.is_none()
        })
    }
}
impl PublicationGate for TypeMatchStorage {
    fn covers(&self, service: ServiceId, target: Destination) -> bool {
        self.group.get().is_some_and(|rows| {
            rows.iter().any(|row| {
                row.context
                    .get()
                    .is_some_and(|ctx| ctx.service == service && ctx.peer == target)
            })
        })
    }
    fn check(&self, service: ServiceId, target: Destination, now: u64) -> Result<()> {
        for row in self.group.get().ok_or(Error::State)? {
            let ctx = row.context.get().ok_or(Error::State)?;
            if ctx.service == service && ctx.peer == target && !row.tx_open(now) {
                return Err(Error::Access);
            }
        }
        Ok(())
    }
}

use super::{CryptoProvider, NativeRoutedBackend, PeerTxDriver, RoutedCounterBank};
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
    fn match_proof(
        &self,
        data: DatagramEndpointHandle,
        control: DatagramEndpointHandle,
        cfg: TypeMatchConfig,
        now: u64,
    ) -> Result<MatchContext> {
        self.node.match_context(
            data,
            control,
            cfg,
            self.io.identity,
            self.io.security,
            self.io.capabilities,
            self.io.adapter,
            now,
        )
    }
    /// Bind fixed trusted product relations before constructing the Native Root.
    /// Control service is private across the entire domain. Actual session ownership,
    /// direction-specific Origin and Hop ACLs, negotiated T class and frame MTU are checked.
    /// # Errors
    /// Non-pristine storage, unrelated endpoints, wrong class, ACL, MTU or colliding services.
    pub fn with_type_match(self, rows: &'static [TypeMatchStorage]) -> Result<Self> {
        if self.lifecycle != ucn_core::Lifecycle::Initialized
            || !self.node.matches.is_empty()
            || rows.is_empty()
            || rows.len() > E
        {
            return Err(Error::Config);
        }
        for (i, row) in rows.iter().enumerate() {
            let c = row.config;
            if row.context.get().is_some()
                || !c.descriptor.valid()
                || (!c.transmit && !c.receive)
                || c.transaction_id == 0
                || c.attempts == 0
                || c.retry_us == 0
                || c.timeout_us == 0
                || ![c.data, c.control]
                    .iter()
                    .all(|h| self.endpoints.iter().flatten().any(|e| e.endpoint == *h))
                || rows[..i].iter().any(|r| r.config.data == c.data)
            {
                return Err(Error::Config);
            }
            let ctx = self.match_proof(c.data, c.control, c, self.now)?;
            for other in &rows[..i] {
                let o = other.config;
                let other = self.view(o.control, self.now)?;
                if ctx.private != other.policy.service
                    || (self.view(o.data, self.now)?.policy.service == ctx.service
                        && o.descriptor != c.descriptor)
                {
                    return Err(Error::Config);
                }
            }
            for item in self.endpoints.iter().flatten() {
                let service = self.view(item.endpoint, self.now)?.policy.service;
                if (service == ctx.private
                    && !rows.iter().any(|r| r.config.control == item.endpoint))
                    || (service == ctx.service
                        && !rows.iter().any(|r| r.config.data == item.endpoint))
                {
                    return Err(Error::Config);
                }
            }
        }
        for row in rows {
            let c = row.config;
            row.context
                .set(Some(self.match_proof(c.data, c.control, c, self.now)?));
        }
        rows[0].group.set(Some(rows));
        self.node.matches = rows;
        Ok(self)
    }
    fn current_pair(
        &self,
        old: MatchContext,
    ) -> Result<(DatagramEndpointHandle, DatagramEndpointHandle)> {
        let handle = |h: DatagramEndpointHandle| {
            self.endpoints
                .iter()
                .flatten()
                .find(|e| e.endpoint.slot() == h.slot())
                .map(|e| e.endpoint)
                .ok_or(Error::Access)
        };
        Ok((handle(old.data)?, handle(old.control)?))
    }
    pub(super) fn refresh_matches(&mut self, now: u64) {
        for row in self.node.matches {
            for lane in [&row.tx, &row.rx] {
                let mut lane = lane.borrow_mut();
                if let Some(h) = lane.holder {
                    if self.node.forget(h).is_ok() {
                        lane.holder = None;
                    }
                }
            }
            let Some(old) = row.context.get() else {
                continue;
            };
            if self.lifecycle != ucn_core::Lifecycle::Running {
                row.fence();
                continue;
            }
            let current = self
                .current_pair(old)
                .and_then(|(d, c)| self.match_proof(d, c, row.config, now));
            let Ok(mut ctx) = current else {
                row.fence();
                continue;
            };
            if ctx.data != old.data || ctx.control != old.control {
                if ctx.data == old.data
                    || ctx.control == old.control
                    || ctx.generation <= old.generation
                    || row.tx.borrow().holder.is_some()
                    || row.rx.borrow().holder.is_some()
                {
                    row.fence();
                    continue;
                }
                *row.tx.borrow_mut() = Direction::new();
                *row.rx.borrow_mut() = Direction::new();
            } else {
                ctx.expires = old.expires.min(ctx.expires);
                row.tx.borrow_mut().limit(ctx.expires);
                row.rx.borrow_mut().limit(ctx.expires);
            }
            row.context.set(Some(ctx));
            if now >= ctx.expires {
                row.fence();
                continue;
            }
            let cfg = row.config;
            if cfg.transmit {
                row.tx.borrow_mut().start(
                    Body {
                        kind: Kind::Request,
                        data_service: ctx.service.get(),
                        generation: ctx.generation,
                        transaction: cfg.transaction_id,
                        desc: cfg.descriptor,
                    },
                    now,
                    ctx.expires,
                    cfg.timeout_us,
                    cfg.attempts,
                );
            }
        }
    }
    pub(super) fn drive_match(&mut self, now: u64) {
        let rows = self.node.matches;
        if rows.is_empty() || self.lifecycle != ucn_core::Lifecycle::Running {
            return;
        }
        // One logical attempt per visit; round robin between peers and directions.
        for _ in 0..2 * rows.len() {
            let i = self.match_cursor % (2 * rows.len());
            self.match_cursor = (i + 1) % (2 * rows.len());
            let row = &rows[i / 2];
            let Some(ctx) = row.context.get() else {
                continue;
            };
            let mut lane = if i % 2 == 0 {
                row.tx.borrow_mut()
            } else {
                row.rx.borrow_mut()
            };
            if lane.holder.is_some()
                || !lane.pending
                || lane.remaining == 0
                || now < lane.due
                || now >= lane.deadline
            {
                continue;
            }
            let Some(body) = lane.body else { continue };
            lane.remaining -= 1;
            lane.due = now.saturating_add(row.config.retry_us);
            let Some(limit) = now.checked_add(self.node.maximum_local_lifetime_us()) else {
                lane.close();
                continue;
            };
            let result = self.node.send(
                ctx.control,
                &body.encode(),
                crate::DatagramSendOptions {
                    traffic_class: TrafficClass::Q2,
                    deadline_us: limit.min(lane.deadline),
                    tracked: true,
                },
                self.io.identity,
                self.io.security,
                now,
            );
            if let Ok(Some(h)) = result {
                lane.holder = Some(h);
                lane.pending = body.kind == Kind::Request;
            }
            break;
        }
    }
    pub(super) fn gate_business(
        &self,
        h: DatagramEndpointHandle,
        out: bool,
        now: u64,
        bytes: usize,
    ) -> Result<()> {
        for row in self.node.matches {
            let ctx = row.context.get().ok_or(Error::State)?;
            if ctx.control == h {
                return Err(Error::Access);
            }
            if ctx.data.slot() == h.slot() {
                if ctx.data != h || !row.admits(out, now, bytes) {
                    return Err(Error::Access);
                }
                self.match_proof(ctx.data, ctx.control, row.config, now)?;
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const GOLD: [u8; 56] = [
        1, 1, 0x12, 0x34, 1, 2, 3, 4, 0, 1, 0, 4, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 2, 3,
        4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27,
        28, 29, 30, 31,
    ];
    fn request() -> Body {
        Body {
            kind: Kind::Request,
            data_service: 0x1234,
            generation: 7,
            transaction: 1,
            desc: TypeDescriptor {
                schema_id: 0x0102_0304,
                revision: 1,
                payload_bytes: 4,
                fingerprint: core::array::from_fn(|i| u8::try_from(i).unwrap()),
            },
        }
    }
    #[test]
    fn golden_and_malformed_type_match() {
        for (kind, k) in [(Kind::Request, 1), (Kind::Confirm, 2), (Kind::Reject, 3)] {
            let b = Body { kind, ..request() };
            let mut wire = GOLD;
            wire[1] = k;
            assert_eq!(b.encode(), wire);
            assert_eq!(Body::decode(&wire), Some(b));
        }
        for (at, bytes) in [
            (0, &[2][..]),
            (1, &[4][..]),
            (2, &[0, 0][..]),
            (2, &[255, 255][..]),
            (4, &[0; 4][..]),
            (8, &[0; 2][..]),
            (10, &[0, 65][..]),
            (12, &[0; 4][..]),
            (16, &[0; 8][..]),
        ] {
            let mut wire = GOLD;
            wire[at..at + bytes.len()].copy_from_slice(bytes);
            assert_eq!(Body::decode(&wire), None);
        }
        assert_eq!(Body::decode(&GOLD[..55]), None);
        assert_eq!(Body::decode(&[1; 57]), None);
    }
    #[test]
    fn stale_and_mismatch_type_match() {
        let req = request();
        let mut tx = Direction::new();
        tx.start(req, 10, 100, 50, 3);
        tx.submitted = true;
        let confirm = Body {
            kind: Kind::Confirm,
            ..req
        };
        tx.reply(
            Body {
                generation: 6,
                ..confirm
            },
            11,
        );
        assert!(!tx.open(11));
        tx.reply(confirm, 60);
        assert!(!tx.open(60));
        let mut rx = Direction::new();
        let mut wrong = req.desc;
        wrong.fingerprint[31] ^= 1;
        rx.request(req, wrong, 10, 100, 50, 3);
        assert!(!rx.open(11));
        assert_eq!(rx.body.unwrap().kind, Kind::Reject);
        rx.request(req, req.desc, 11, 100, 50, 3);
        assert!(!rx.open(11));
        let mut good = Direction::new();
        good.request(req, req.desc, 10, 100, 50, 3);
        good.request(
            Body {
                transaction: 2,
                ..req
            },
            wrong,
            11,
            100,
            50,
            3,
        );
        assert!(good.open(61));
        assert!(!good.open(100));
        assert_eq!(good.body.unwrap(), confirm);
    }
    #[test]
    fn confirmation_before_first_driver_submission_cannot_open_business() {
        let mut tx = Direction::new();
        tx.start(request(), 10, 100, 50, 3);
        tx.reply(
            Body {
                kind: Kind::Confirm,
                ..request()
            },
            11,
        );
        assert!(!tx.open(11));
    }
    #[test]
    fn exact_reply_only_and_no_cross_direction_grant() {
        let req = request();
        let confirm = Body {
            kind: Kind::Confirm,
            ..req
        };
        let mut tx = Direction::new();
        let mut rx = Direction::new();
        tx.start(req, 10, 90, 20, 2);
        tx.submitted = true;
        let mut changed = confirm;
        changed.desc.fingerprint[31] ^= 1;
        tx.reply(changed, 11);
        tx.reply(
            Body {
                transaction: 2,
                ..confirm
            },
            12,
        );
        assert!(!tx.open(12));
        tx.reply(confirm, 13);
        assert!(tx.open(30));
        assert!(!rx.open(30));
        rx.request(req, req.desc, 14, 90, 20, 2);
        rx.pending = false;
        rx.request(
            Body {
                desc: changed.desc,
                ..req
            },
            req.desc,
            15,
            90,
            20,
            2,
        );
        assert!(rx.open(15));
        assert!(!rx.pending);
        rx.request(req, req.desc, 16, 90, 20, 2);
        assert!(rx.pending);
        tx.reply(confirm, 89);
        assert!(!tx.open(90));
        let mut overflow = Direction::new();
        overflow.start(req, u64::MAX - 4, u64::MAX, 5, 2);
        assert!(overflow.phase == Phase::Closed);
    }
    #[test]
    fn ready_gate_denies_authenticated_short_or_oversize_sample() {
        let r = request();
        let mut rx = Direction::new();
        rx.request(r, r.desc, 10, 90, 20, 2);
        assert!(!rx.admits(11, 4, 3));
        assert!(rx.admits(11, 4, 4));
        assert!(!rx.admits(11, 4, 5));
    }

    #[test]
    fn shortened_parent_deadline_bounds_open_and_pending_directions() {
        let r = request();
        let mut rx = Direction::new();
        rx.request(r, r.desc, 10, 90, 80, 2);
        rx.limit(35);
        rx.limit(70);
        assert!(rx.open(34));
        assert!(!rx.open(35));
        assert_eq!(rx.deadline, 35);
    }

    #[test]
    fn shared_control_budget_uses_exact_relation_and_job_generation() {
        let control = DatagramEndpointHandle::fixture(0);
        let create = |slot, payload_bytes| {
            let data = DatagramEndpointHandle::fixture(slot);
            let service = ServiceId::new(40 + u16::try_from(slot).unwrap()).unwrap();
            let row = TypeMatchStorage::new(TypeMatchConfig {
                data,
                control,
                descriptor: TypeDescriptor {
                    payload_bytes,
                    ..request().desc
                },
                receive: true,
                transmit: true,
                transaction_id: 1,
                attempts: 1,
                retry_us: 1,
                timeout_us: 10,
            });
            row.context.set(Some(MatchContext {
                data,
                control,
                service,
                private: ServiceId::new(40).unwrap(),
                peer: Destination {
                    address: ucn_types::NodeAddress::new(7, ucn_types::AddressWidth::A1).unwrap(),
                    binding: ucn_types::BindingGeneration::active(1).unwrap(),
                },
                generation: 1,
                expires: 100,
            }));
            row
        };
        let small = create(1, 4);
        let large = create(2, 64);
        let attempt = DatagramTxHandle::fixture(0, 1);
        let later = DatagramTxHandle::fixture(0, 2);
        small.tx.borrow_mut().holder = Some(attempt);
        large.rx.borrow_mut().holder = Some(later);
        assert_eq!(small.control_payload_budget(control, attempt), Some(4));
        assert_eq!(small.control_payload_budget(control, later), None);
        assert_eq!(large.control_payload_budget(control, attempt), None);
        assert_eq!(large.control_payload_budget(control, later), Some(64));
    }
}
