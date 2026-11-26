//! Fixed first-edition UART carrier. Its escaping/CRC is outside the UCN Wire.
use crate::{
    AdapterEventIngress, DriverCancel, DriverSubmit, LinkHandle, RxMeta, TerminalOutcome, TxDriver,
    TxToken,
};
use ucn_types::{Error, Result};

/// Maximum unchanged UCN frame carried on this product link.
pub const FRAME_MAX: usize = 160;
/// Maximum encoded UART bytes including delimiters and escaped checksum.
pub const CARRIER_MAX: usize = 2 + 2 * (FRAME_MAX + 2);
const DELIM: u8 = 0xc0;
const ESC: u8 = 0xdb;
const ESC_DELIM: u8 = 0xdc;
const ESC_ESC: u8 = 0xdd;

fn crc(bytes: &[u8]) -> u16 {
    let mut value = 0xffff_u16;
    for &byte in bytes {
        value ^= u16::from(byte) << 8;
        for _ in 0..8 {
            value = (value << 1) ^ if value & 0x8000 == 0 { 0 } else { 0x1021 };
        }
    }
    value
}

fn escape(byte: u8) -> Option<u8> {
    match byte {
        DELIM => Some(ESC_DELIM),
        ESC => Some(ESC_ESC),
        _ => None,
    }
}

/// Produce a carrier frame without editing the logical packet.
///
/// # Errors
/// Length must be nonzero and at most [`FRAME_MAX`]; on error output is unchanged.
pub fn encode(frame: &[u8], output: &mut [u8]) -> Result<usize> {
    if frame.is_empty() || frame.len() > FRAME_MAX {
        return Err(Error::Argument);
    }
    let checksum = crc(frame).to_be_bytes();
    let bytes = frame.iter().chain(&checksum).copied();
    let needed = 2 + bytes
        .clone()
        .map(|byte| 1 + usize::from(escape(byte).is_some()))
        .sum::<usize>();
    if output.len() < needed {
        return Err(Error::NoSpace);
    }
    output[0] = DELIM;
    let mut offset = 1;
    for byte in bytes {
        if let Some(replacement) = escape(byte) {
            output[offset] = ESC;
            output[offset + 1] = replacement;
            offset += 2;
        } else {
            output[offset] = byte;
            offset += 1;
        }
    }
    output[offset] = DELIM;
    Ok(needed)
}

/// Result of feeding one byte to the fixed-capacity receiver.
#[derive(Debug, Eq, PartialEq)]
pub enum Receive<'a> {
    /// No complete packet.
    More,
    /// Packet passed carrier framing/CRC, not protocol authentication.
    Frame(&'a [u8]),
    /// The candidate was discarded at its delimiter.
    Discarded,
}

/// One receiver per physical Link; reset on replacement, never carry partial bytes over.
pub struct Rx {
    body: [u8; FRAME_MAX + 2],
    used: usize,
    active: bool,
    escaped: bool,
    discard: bool,
}

impl Default for Rx {
    fn default() -> Self {
        Self::new()
    }
}

impl Rx {
    /// Start unsynchronized until the first delimiter arrives.
    #[must_use]
    pub const fn new() -> Self {
        Self {
            body: [0; FRAME_MAX + 2],
            used: 0,
            active: false,
            escaped: false,
            discard: false,
        }
    }

    /// Consume one physical byte. A delimiter closes the current body and arms the next one.
    pub fn push(&mut self, mut byte: u8) -> Receive<'_> {
        if byte == DELIM {
            let candidate = self.used;
            let faulty = self.discard || self.escaped;
            self.active = true;
            self.used = 0;
            self.escaped = false;
            self.discard = false;
            if !faulty && candidate == 0 {
                return Receive::More;
            }
            if !faulty && candidate > 2 {
                let n = candidate - 2;
                if crc(&self.body[..n]) == u16::from_be_bytes([self.body[n], self.body[n + 1]]) {
                    return Receive::Frame(&self.body[..n]);
                }
            }
            return Receive::Discarded;
        }
        if !self.active || self.discard {
            return Receive::More;
        }
        if self.escaped {
            self.escaped = false;
            byte = match byte {
                ESC_DELIM => DELIM,
                ESC_ESC => ESC,
                _ => {
                    self.discard = true;
                    return Receive::More;
                }
            };
        } else if byte == ESC {
            self.escaped = true;
            return Receive::More;
        }
        if self.used == self.body.len() {
            self.discard = true;
        } else {
            self.body[self.used] = byte;
            self.used += 1;
        }
        Receive::More
    }

    /// Decode one carrier byte and publish exactly one complete frame when available.
    /// A frame larger than the current physical MTU, disabled RX, or a full queue
    /// is an ordinary whole-frame drop, so the next byte can still be processed.
    ///
    /// # Errors
    /// An unrelated/stale Link or unexpected Adapter fault is returned to the port owner.
    pub fn push_to_ingress<const L: usize, const T: usize, const R: usize, const B: usize>(
        &mut self,
        byte: u8,
        ingress: &AdapterEventIngress<L, T, R, B>,
        link: LinkHandle,
        meta: RxMeta,
    ) -> Result<bool> {
        let Receive::Frame(frame) = self.push(byte) else {
            return Ok(false);
        };
        ingress.validate_link_shape(link)?;
        match ingress.rx_publish(link, frame, meta) {
            Ok(_) => Ok(true),
            Err(Error::Argument | Error::NoSpace | Error::State) => Ok(false),
            Err(error) => Err(error),
        }
    }
}

/// ESP32-S3 FIFO-to-shifter transition guard. Timing alone is not completion proof.
pub struct IdleGuard {
    first_empty_us: Option<u64>,
}

impl Default for IdleGuard {
    fn default() -> Self {
        Self::new()
    }
}

impl IdleGuard {
    /// No observation yet. Reset after each nonempty FIFO write.
    #[must_use]
    pub const fn new() -> Self {
        Self {
            first_empty_us: None,
        }
    }

    /// Request a fresh hardware sample after settling from the first observed empty FIFO.
    pub fn observe(&mut self, now_us: u64, fifo_empty: bool, shifter_idle: bool) -> bool {
        if !fifo_empty {
            self.first_empty_us = None;
            return false;
        }
        if let Some(elapsed) = self
            .first_empty_us
            .and_then(|first| now_us.checked_sub(first))
        {
            return elapsed >= 10 && shifter_idle;
        }
        self.first_empty_us = Some(now_us);
        false
    }
}

/// Single fixed TX holder for a point-to-point UART, implementing the Adapter SPI.
pub struct Tx {
    link: LinkHandle,
    token: Option<TxToken>,
    carrier: [u8; CARRIER_MAX],
    length: usize,
    offset: usize,
    complete: bool,
    closed: bool,
}

impl Tx {
    /// Bind to an actual Link handle obtained from Adapter, not to a configured generation.
    #[must_use]
    pub const fn new(link: LinkHandle) -> Self {
        Self {
            link,
            token: None,
            carrier: [0; CARRIER_MAX],
            length: 0,
            offset: 0,
            complete: false,
            closed: false,
        }
    }

    /// Bind a newer physical handle on the same slot after the original token is gone.
    ///
    /// # Errors
    /// An occupied holder, another Adapter/slot, or an old handle is rejected.
    pub fn rebind(&mut self, link: LinkHandle) -> Result<()> {
        if self.closed
            || self.token.is_some()
            || link.adapter_instance != self.link.adapter_instance
            || link.slot() != self.link.slot()
            || link.instance_generation() <= self.link.instance_generation()
        {
            return Err(Error::State);
        }
        self.link = link;
        Ok(())
    }

    /// Remaining bytes the nonblocking HAL may attempt to write, in order.
    #[must_use]
    pub fn window(&self) -> &[u8] {
        &self.carrier[self.offset..self.length]
    }

    /// Quarantine admission after a physical error without discarding a held token.
    pub fn close_admission(&mut self) {
        self.closed = true;
    }

    /// Account only bytes explicitly accepted by the HAL (zero means backpressure).
    ///
    /// # Errors
    /// Oversized progress, no pending token, or already terminal.
    pub fn advance(&mut self, accepted: usize) -> Result<()> {
        if self.token.is_none() || self.complete || accepted > self.window().len() {
            return Err(Error::Argument);
        }
        self.offset += accepted;
        Ok(())
    }

    /// Notify only after the hardware FIFO and transmit shifter are both idle.
    /// FIFO write success or a deadline is not this proof.
    pub fn observe_idle(&mut self) -> bool {
        if self.token.is_none() || self.offset != self.length {
            return false;
        }
        self.complete = true;
        true
    }

    /// The exact success fact, retained across a failed ingress publication.
    #[must_use]
    pub fn terminal(&self) -> Option<TxToken> {
        if self.complete { self.token } else { None }
    }

    /// Retire the driver-owned copy after the Adapter has accepted the completion fact.
    ///
    /// # Errors
    /// A different token or an attempt before true idle leaves the copy in place.
    pub fn acknowledge(&mut self, token: TxToken) -> Result<()> {
        if self.terminal() != Some(token) {
            return Err(Error::State);
        }
        self.release();
        Ok(())
    }

    fn release(&mut self) {
        self.token = None;
        self.length = 0;
        self.offset = 0;
        self.complete = false;
    }
}

impl TxDriver for Tx {
    fn submit(&mut self, link: LinkHandle, frame: &[u8], token: TxToken) -> DriverSubmit {
        if link != self.link
            || token.adapter_instance != link.adapter_instance
            || token.link_slot != link.slot
            || token.link_handle_generation != link.handle_generation
            || token.link_instance_generation != link.link_instance_generation
        {
            return DriverSubmit::Complete(TerminalOutcome::Failure(Error::Argument));
        }
        if self.closed || self.token.is_some() {
            return DriverSubmit::NotSubmitted;
        }
        let length = match encode(frame, &mut self.carrier) {
            Ok(length) => length,
            Err(error) => return DriverSubmit::Complete(TerminalOutcome::Failure(error)),
        };
        self.length = length;
        self.token = Some(token);
        DriverSubmit::Submitted
    }

    fn cancel(&mut self, token: TxToken) -> DriverCancel {
        // C's Adapter fences a non-provable cancellation. Keep the same
        // obligation on Rust until the serial pump observes true completion.
        if self.token != Some(token) || self.offset != 0 {
            return DriverCancel::Unknown;
        }
        self.release();
        DriverCancel::Cancelled
    }
}
