pub const PRODUCT_VERSION: &str = env!("CARGO_PKG_VERSION");
pub const APPLICATION_TITLE: &str = concat!("IssacOnlineSync ", env!("CARGO_PKG_VERSION"));
pub const IPC_MAPPING_PREFIX: &str = concat!(r"Local\IsaacSync.", env!("CARGO_PKG_VERSION"), ".");
