//! First-edition UART carrier vectors and physical-to-Adapter lifecycle tests.
use ucn_adapter::product_uart::{CARRIER_MAX, FRAME_MAX, IdleGuard, Receive, Rx, Tx, encode};
use ucn_adapter::{
    AdapterEventIngress, AdapterOwner, DriverSubmit, RxMeta, TerminalOutcome, TxDriver, TxState,
};
use ucn_types::Error;

#[test]
fn transient_idle_after_last_byte_enters_shifter_is_not_completion() {
    let mut guard = IdleGuard::new();
    assert!(!guard.observe(100, false, false)); // FIFO holds bytes long after the last write
    assert!(!guard.observe(800, true, true)); // misleading idle at the FIFO-to-shifter transition
    assert!(!guard.observe(809, true, true));
    assert!(!guard.observe(810, true, false));
    assert!(guard.observe(811, true, true));
    assert!(!guard.observe(812, false, true)); // FIFO no longer continuously empty
    assert!(!guard.observe(813, true, true));
    assert!(!guard.observe(1, true, true)); // clock rollback fails closed
}

#[test]
fn smaller_link_drops_oversize_carrier_then_publishes_next_frame() {
    let ingress = AdapterEventIngress::<1, 2, 2, FRAME_MAX>::new(306).unwrap();
    let mut adapter = AdapterOwner::new(306, &ingress).unwrap();
    let link = adapter.open_link(0, 3, 127).unwrap();
    adapter.try_set_rx_enabled(true).unwrap();
    let mut rx = Rx::new();
    let meta = RxMeta {
        timestamp_us: 33,
        sender_discriminator: 7,
    };
    let mut carrier = [0; CARRIER_MAX];
    let n = encode(&[0x44; 128], &mut carrier).unwrap();
    for &byte in &carrier[..n] {
        assert!(!rx.push_to_ingress(byte, &ingress, link, meta).unwrap());
    }
    let n = encode(&[0x61], &mut carrier).unwrap();
    for (index, &byte) in carrier[..n].iter().enumerate() {
        assert_eq!(
            rx.push_to_ingress(byte, &ingress, link, meta),
            Ok(index + 1 == n)
        );
    }
    let mut outcome = [0; FRAME_MAX];
    let view = adapter.rx_claim(&mut outcome).unwrap();
    assert_eq!(outcome[0], 0x61);
    adapter.rx_retire(view.token).unwrap();
    assert_eq!(adapter.rx_claim(&mut outcome), Err(Error::NotFound));
}

#[test]
fn golden_escape_crc_and_resynchronization() {
    let frame = [0x61, 0xc0, 0xdb, 0x01];
    let golden = [0xc0, 0x61, 0xdb, 0xdc, 0xdb, 0xdd, 0x01, 0x54, 0xad, 0xc0];
    let mut output = [0xaa; CARRIER_MAX];
    assert!(encode(&frame, &mut output[..golden.len() - 1]).is_err());
    assert!(output.iter().all(|b| *b == 0xaa));
    let n = encode(&frame, &mut output).unwrap();
    assert_eq!(&output[..n], &golden);

    let mut rx = Rx::new();
    for &byte in &golden[..n - 1] {
        assert_eq!(rx.push(byte), Receive::More);
    }
    assert_eq!(rx.push(0xc0), Receive::Frame(&frame));

    output[n - 2] ^= 1;
    for &byte in &output[..n - 1] {
        assert_eq!(rx.push(byte), Receive::More);
    }
    assert_eq!(rx.push(0xc0), Receive::Discarded);

    for byte in [0xdb, 0x01, 0x61, 0x9d, 0x77] {
        assert_eq!(rx.push(byte), Receive::More);
    }
    assert_eq!(rx.push(0xc0), Receive::Discarded);
    for _ in 0..FRAME_MAX + 3 {
        assert_eq!(rx.push(0x61), Receive::More);
    }
    assert_eq!(rx.push(0xc0), Receive::Discarded);
    for &byte in &golden[1..n - 1] {
        assert_eq!(rx.push(byte), Receive::More);
    }
    assert_eq!(rx.push(0xc0), Receive::Frame(&frame));
}

#[test]
fn completion_requires_fifo_progress_and_physical_idle() {
    let ingress = AdapterEventIngress::<1, 2, 2, FRAME_MAX>::new(305).unwrap();
    let mut adapter = AdapterOwner::new(305, &ingress).unwrap();
    let link = adapter.open_link(0, 3, FRAME_MAX).unwrap();
    let mut driver = Tx::new(link);
    let token = adapter.tx_reserve(link, 1).unwrap();
    let sentinel = adapter.tx_reserve(link, 2).unwrap();
    assert_eq!(
        adapter
            .tx_submit(token, &[0x61], &mut driver)
            .unwrap()
            .state,
        TxState::Submitted
    );
    assert_eq!(
        adapter
            .tx_submit(sentinel, &[0x62], &mut driver)
            .unwrap()
            .state,
        TxState::NotSubmitted
    );
    let golden = [0xc0, 0x61, 0x9d, 0x77, 0xc0];
    assert_eq!(driver.window(), &golden);
    assert!(driver.advance(6).is_err());
    assert!(!driver.observe_idle());
    driver.advance(2).unwrap();
    assert_eq!(driver.window(), &golden[2..]);
    assert_eq!(adapter.tx_cancel(token, &mut driver), Err(Error::InDoubt));
    driver.close_admission();
    driver.advance(3).unwrap();
    assert_eq!(driver.terminal(), None);
    assert!(adapter.tx_retire(token).is_err());
    assert!(driver.observe_idle());
    assert_eq!(driver.terminal(), Some(token));
    assert!(driver.acknowledge(sentinel).is_err());
    ingress
        .tx_complete(token, TerminalOutcome::Success)
        .unwrap();
    driver.acknowledge(token).unwrap();
    assert_eq!(adapter.tx_view(token).unwrap().state, TxState::Completed);
    adapter.tx_retire(token).unwrap();
    assert_eq!(driver.terminal(), None);
    assert_eq!(
        driver.submit(link, &[0x61], sentinel),
        DriverSubmit::NotSubmitted
    );
}
