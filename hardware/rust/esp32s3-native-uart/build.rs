fn main() {
    println!("cargo:rustc-link-arg-bin=uart-port-link-check=-Tlinkall.x");
    println!("cargo:rustc-link-arg-bin=uart-port-link-check=-nostartfiles");
}
