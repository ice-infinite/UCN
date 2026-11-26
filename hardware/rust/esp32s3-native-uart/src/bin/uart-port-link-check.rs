//! Forces target code generation for the product port without opening any UART.
#![no_std]
#![no_main]
#![forbid(unsafe_code)]

use ucn_adapter::{AdapterEventIngress, DriverCancel, DriverSubmit, LinkHandle, TxDriver, TxToken};
use ucn_esp32s3_native_uart::{UartDriver, UartPump};
use ucn_runtime::PeerTxDriver;

#[esp_hal::main]
fn main() -> ! {
    // Real code and peripheral dependency are linked; no Pin or Port is configured.
    // Coerce zero-sized function *items* to real function addresses before black_box.
    type Pump = UartPump<'static, 'static>;
    type Driver = UartDriver<'static>;
    type Ingress = AdapterEventIngress<1, 2, 2, 160>;
    let poll: fn(&mut Pump, &Ingress, u64) -> ucn_types::Result<()> = Pump::poll;
    let submit: fn(&mut Driver, LinkHandle, &[u8], TxToken) -> DriverSubmit = Driver::submit;
    let cancel: fn(&mut Driver, TxToken) -> DriverCancel = Driver::cancel;
    let directed: fn(&mut Driver, LinkHandle, u32, &[u8], TxToken) -> DriverSubmit =
        Driver::submit_peer;
    core::hint::black_box((poll, submit, cancel, directed));
    loop {
        core::hint::spin_loop();
    }
}

#[panic_handler]
fn panic(_: &core::panic::PanicInfo<'_>) -> ! {
    loop {
        core::hint::spin_loop();
    }
}
