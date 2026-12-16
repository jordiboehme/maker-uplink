//! Find boxes on the local network with mDNS.

use std::collections::HashMap;
use std::net::SocketAddr;
use std::time::{Duration, Instant};

use mdns_sd::{ScopedIp, ServiceDaemon, ServiceEvent};

use crate::error::ClientError;

/// A box that announced itself.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FoundBox {
    pub id: String,
    pub name: String,
    pub addr: SocketAddr,
    pub versions: Vec<u8>,
    pub state: String,
    pub pairing: bool,
}

/// The mDNS service type of a box.
pub const SERVICE_TYPE: &str = "_maker-uplink._tcp.local.";

/// Read the TXT keys of a box. `id` and `proto` are required.
pub fn parse_txt(
    host_addr: SocketAddr,
    txt: &HashMap<String, String>,
) -> Result<FoundBox, ClientError> {
    let missing =
        |key: &str| ClientError::Protocol(format!("The announcement of the box has no \"{key}\"."));
    let id = txt
        .get("id")
        .filter(|v| !v.is_empty())
        .ok_or_else(|| missing("id"))?;
    let proto = txt.get("proto").ok_or_else(|| missing("proto"))?;
    let versions = proto
        .split(',')
        .map(|v| v.trim().parse::<u8>())
        .collect::<Result<Vec<u8>, _>>()
        .map_err(|_| {
            ClientError::Protocol(format!(
                "The box announces the protocol versions \"{proto}\". That is not a list of numbers."
            ))
        })?;
    Ok(FoundBox {
        id: id.clone(),
        name: txt.get("name").cloned().unwrap_or_else(|| id.clone()),
        addr: host_addr,
        versions,
        state: txt.get("state").cloned().unwrap_or_default(),
        pairing: txt.get("pairing").is_some_and(|v| v == "1"),
    })
}

/// Look for boxes for `timeout`. A box that is seen more than once (by `id`)
/// is listed once. A box whose announcement cannot be read is skipped.
pub fn browse(timeout: Duration) -> Result<Vec<FoundBox>, ClientError> {
    let net = |e: mdns_sd::Error| ClientError::Io(format!("The search on the network failed: {e}"));
    let daemon = ServiceDaemon::new().map_err(net)?;
    let events = daemon.browse(SERVICE_TYPE).map_err(net)?;
    let deadline = Instant::now() + timeout;
    let mut found: Vec<FoundBox> = Vec::new();
    while let Some(left) = deadline.checked_duration_since(Instant::now()) {
        let Ok(event) = events.recv_timeout(left) else {
            break;
        };
        let ServiceEvent::ServiceResolved(service) = event else {
            continue;
        };
        let addrs = service.get_addresses();
        // An IPv4 address needs no scope, so it goes first.
        let Some(ip) = addrs
            .iter()
            .find(|a| matches!(a, ScopedIp::V4(_)))
            .or_else(|| addrs.iter().next())
        else {
            continue;
        };
        let txt: HashMap<String, String> = service
            .get_properties()
            .iter()
            .map(|p| (p.key().to_string(), p.val_str().to_string()))
            .collect();
        let addr = SocketAddr::new(ip.to_ip_addr(), service.get_port());
        if let Ok(b) = parse_txt(addr, &txt) {
            match found.iter_mut().find(|f| f.id == b.id) {
                Some(old) => *old = b,
                None => found.push(b),
            }
        }
    }
    let _ = daemon.shutdown();
    Ok(found)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn addr() -> SocketAddr {
        "192.168.1.20:6060".parse().unwrap()
    }

    fn txt(pairs: &[(&str, &str)]) -> HashMap<String, String> {
        pairs
            .iter()
            .map(|(k, v)| (k.to_string(), v.to_string()))
            .collect()
    }

    #[test]
    fn parse_txt_reads_all_fields() {
        let t = txt(&[
            ("id", "a1b2c3d4e5f6"),
            ("name", "Plotter box"),
            ("proto", "1,2"),
            ("state", "idle"),
            ("pairing", "1"),
        ]);
        let b = parse_txt(addr(), &t).unwrap();
        assert_eq!(
            b,
            FoundBox {
                id: "a1b2c3d4e5f6".into(),
                name: "Plotter box".into(),
                addr: addr(),
                versions: vec![1, 2],
                state: "idle".into(),
                pairing: true,
            }
        );
        let t = txt(&[("id", "a1b2c3d4e5f6"), ("proto", "1"), ("pairing", "0")]);
        assert!(!parse_txt(addr(), &t).unwrap().pairing);
    }

    #[test]
    fn parse_txt_without_proto_is_an_error() {
        let t = txt(&[("id", "a1b2c3d4e5f6"), ("name", "x")]);
        assert!(matches!(
            parse_txt(addr(), &t),
            Err(ClientError::Protocol(_))
        ));
        let t = txt(&[("id", "a1b2c3d4e5f6"), ("proto", "one")]);
        assert!(parse_txt(addr(), &t).is_err());
    }
}
