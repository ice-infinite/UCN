//! Dedicated ESP32-S3 UART1 pump for the first-edition Native backend.
//! This library does not select pins, credentials, or persistent partitions.
#![no_std]
#![forbid(unsafe_code)]

use core::cell::RefCell;
use esp_hal::Blocking;
use esp_hal::gpio::interconnect::{PeripheralInput, PeripheralOutput};
use esp_hal::peripherals::UART1;
use esp_hal::time::Instant;
use esp_hal::uart::{Config, Uart};
use ucn_adapter::product_uart::{IdleGuard, Rx, Tx};
use ucn_adapter::{
    AdapterEventIngress, DriverCancel, DriverSubmit, LinkHandle, RxMeta, TerminalOutcome, TxDriver,
    TxToken,
};
use ucn_runtime::PeerTxDriver;
use ucn_types::{Error, Result};

const BUDGET_BYTES: usize = 32;

/// One holder for one Link. Keep pump and protocol on the same task (`!Sync`).
pub struct UartTx {
    link: LinkHandle,
    locator: u32,
    tx: RefCell<Tx>,
}

impl UartTx {
    /// The exact peer locator is configuration, not authorization or a principal.
    pub fn new(link: LinkHandle, locator: u32) -> Result<Self> {
        if locator == 0 {
            return Err(Error::Argument);
        }
        Ok(Self {
            link,
            locator,
            tx: RefCell::new(Tx::new(link)),
        })
    }

    /// Give the unique runtime a Driver; the pump retains no Owner reference.
    pub fn driver(&self) -> UartDriver<'_> {
        UartDriver(self)
    }
}

pub struct UartDriver<'a>(&'a UartTx);

impl TxDriver for UartDriver<'_> {
    fn submit(&mut self, link: LinkHandle, frame: &[u8], token: TxToken) -> DriverSubmit {
        self.0
            .tx
            .try_borrow_mut()
            .map_or(DriverSubmit::NotSubmitted, |mut tx| {
                tx.submit(link, frame, token)
            })
    }

    fn cancel(&mut self, token: TxToken) -> DriverCancel {
        self.0
            .tx
            .try_borrow_mut()
            .map_or(DriverCancel::Unknown, |mut tx| tx.cancel(token))
    }
}

impl PeerTxDriver for UartDriver<'_> {
    fn submit_peer(
        &mut self,
        link: LinkHandle,
        locator: u32,
        frame: &[u8],
        token: TxToken,
    ) -> DriverSubmit {
        if locator != self.0.locator {
            return DriverSubmit::Complete(TerminalOutcome::Failure(Error::Access));
        }
        self.submit(link, frame, token)
    }
}

/// Consumes UART1 so FIFO and shifter status cannot come from another peripheral.
pub struct UartPump<'d, 'a> {
    uart: Uart<'d, Blocking>,
    link: &'a UartTx,
    rx: Rx,
    idle: IdleGuard,
    wrote_fifo: bool,
    rx_faulted: bool,
    tx_faulted: bool,
}

impl<'d, 'a> UartPump<'d, 'a> {
    /// Pin choice and baud rate are explicit board policy, outside UCN.
    pub fn new(
        uart: UART1<'d>,
        tx: impl PeripheralOutput<'d>,
        rx: impl PeripheralInput<'d>,
        baud_rate: u32,
        link: &'a UartTx,
    ) -> Result<Self> {
        // Default is binary-transparent 8N1 with all physical RX errors reported.
        let uart = Uart::new(uart, Config::default().with_baudrate(baud_rate))
            .map_err(|_| Error::Config)?
            .with_tx(tx)
            .with_rx(rx);
        Ok(Self {
            uart,
            link,
            rx: Rx::new(),
            idle: IdleGuard::new(),
            wrote_fifo: false,
            rx_faulted: false,
            tx_faulted: false,
        })
    }

    /// Process bounded FIFO work once. Caller fences on `Err(InDoubt)`;
    /// no physical error or timeout manufactures a TX completion.
    pub fn poll<const L: usize, const T: usize, const R: usize, const B: usize>(
        &mut self,
        ingress: &AdapterEventIngress<L, T, R, B>,
        timestamp_us: u64,
    ) -> Result<()> {
        if self.tx_faulted {
            return Err(Error::InDoubt);
        }
        if self.rx_faulted {
            if self.wrote_fifo {
                self.poll_tx(ingress)?; // only the physically-started old obligation can drain
            }
            return Err(Error::InDoubt);
        }
        let mut bytes = [0; BUDGET_BYTES];
        let read = match self.uart.read_buffered(&mut bytes) {
            Ok(n) => n,
            Err(_) => {
                self.rx = Rx::new();
                self.rx_faulted = true;
                self.link
                    .tx
                    .try_borrow_mut()
                    .map_err(|_| Error::State)?
                    .close_admission();
                if self.wrote_fifo {
                    self.poll_tx(ingress)?;
                }
                return Err(Error::InDoubt);
            }
        };
        for &byte in &bytes[..read] {
            self.rx.push_to_ingress(
                byte,
                ingress,
                self.link.link,
                RxMeta {
                    timestamp_us,
                    sender_discriminator: self.link.locator,
                },
            )?;
        }
        self.poll_tx(ingress)
    }

    fn poll_tx<const L: usize, const T: usize, const R: usize, const B: usize>(
        &mut self,
        ingress: &AdapterEventIngress<L, T, R, B>,
    ) -> Result<()> {
        let mut tx = self.link.tx.try_borrow_mut().map_err(|_| Error::State)?;
        let remaining = tx.window();
        if !remaining.is_empty() && self.uart.write_ready() {
            let count = remaining.len().min(BUDGET_BYTES);
            match self.uart.write(&remaining[..count]) {
                Ok(n) => {
                    tx.advance(n)?;
                    self.idle = IdleGuard::new();
                    self.wrote_fifo = true;
                }
                Err(_) => {
                    tx.close_admission();
                    self.tx_faulted = true;
                    return Err(Error::InDoubt);
                }
            }
            return Ok(());
        }
        if remaining.is_empty() && self.wrote_fifo {
            let regs = UART1::regs();
            let now = Instant::now().duration_since_epoch().as_micros();
            if self.idle.observe(
                now,
                regs.status().read().txfifo_cnt().bits() == 0,
                regs.fsm_status().read().st_utx_out().bits() == 0,
            ) {
                let _ = tx.observe_idle();
            }
        }
        if let Some(token) = tx.terminal() {
            ingress.tx_complete(token, TerminalOutcome::Success)?;
            tx.acknowledge(token)?;
            self.wrote_fifo = false;
        }
        Ok(())
    }
}
