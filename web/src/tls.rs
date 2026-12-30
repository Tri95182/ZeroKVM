//! Our own certificate, and the address people reach us at.

use crate::files::{Files, hex, unhex};
use rcgen::{CertificateParams, DistinguishedName, DnType, ExtendedKeyUsagePurpose, KeyPair, KeyUsagePurpose, SanType};
use std::net::{IpAddr, Ipv4Addr};
use std::sync::Arc;
use std::time::{SystemTime, UNIX_EPOCH};
use time::OffsetDateTime;
use tokio_rustls::rustls::pki_types::{CertificateDer, PrivatePkcs8KeyDer};
use tokio_rustls::rustls::{CipherSuite, ServerConfig, crypto::ring, version};

const DAY: i64 = 86_400;
/// Apple's devices refuse certificates valid for longer than 825 days.
const VALID: i64 = 800 * DAY;
/// The clock may be wrong until the device has been online; it is never before this (December 2026).
const EARLIEST: i64 = 1_797_000_000;

pub struct Certificate {
    pub config: Arc<ServerConfig>,
    /// The start of its SHA-256, as browsers show it.
    pub fingerprint: String,
}

/// The stored certificate, or a new one if there is none or it is about to end.
pub fn certificate(files: &Files) -> Result<Certificate, String> {
    let clock = SystemTime::now().duration_since(UNIX_EPOCH).map_or(0, |d| d.as_secs() as i64);
    let now = clock.max(EARLIEST);
    if let Some(c) = files.read("certificate").and_then(|t| load(&t, now)) {
        return Ok(c);
    }
    let text = make(now)?;
    files.write("certificate", &text).map_err(|e| format!("can't store the certificate: {e}"))?;
    load(&text, now).ok_or_else(|| "the new certificate doesn't work".into())
}

fn make(now: i64) -> Result<String, String> {
    let fail = |e: rcgen::Error| e.to_string();
    let date = |t| OffsetDateTime::from_unix_timestamp(t).map_err(|e| e.to_string());
    let (from, to) = (now - DAY, now - DAY + VALID);
    let mut p = CertificateParams::new(vec!["zerokvm.local".into(), "localhost".into()]).map_err(fail)?;
    p.subject_alt_names.extend(addresses().into_iter().map(|a| SanType::IpAddress(IpAddr::V4(a.ip))));
    p.distinguished_name = DistinguishedName::new();
    p.distinguished_name.push(DnType::CommonName, "ZeroKVM");
    p.key_usages = vec![KeyUsagePurpose::DigitalSignature];
    p.extended_key_usages = vec![ExtendedKeyUsagePurpose::ServerAuth];
    p.not_before = date(from)?;
    p.not_after = date(to)?;
    let key = KeyPair::generate().map_err(fail)?;
    let cert = p.self_signed(&key).map_err(fail)?;
    Ok(format!("{from} {to}\n{}\n{}\n", hex(cert.der()), hex(&key.serialize_der())))
}

fn load(text: &str, now: i64) -> Option<Certificate> {
    let mut lines = text.lines();
    let (from, to) = lines.next()?.split_once(' ')?;
    if now < from.parse().ok()? || now > to.parse::<i64>().ok()? - 30 * DAY {
        return None;
    }
    let (cert, key) = (unhex(lines.next()?)?, unhex(lines.next()?)?);
    let sha = ::ring::digest::digest(&::ring::digest::SHA256, &cert);
    let fingerprint = sha.as_ref()[..8].iter().map(|b| format!("{b:02X}")).collect::<Vec<_>>().join(":");
    // It lacks the newest key exchange; the library that has it is far bigger and written in C.
    #[allow(deprecated)]
    let mut provider = ring::default_provider();
    // This processor has no AES instructions, and ChaCha20 is several times faster without them.
    provider.cipher_suites.sort_by_key(|s| !matches!(s.suite(), CipherSuite::TLS13_CHACHA20_POLY1305_SHA256));
    let mut config = ServerConfig::builder_with_provider(Arc::new(provider))
        .with_protocol_versions(&[&version::TLS13, &version::TLS12])
        .ok()?
        .with_no_client_auth()
        .with_single_cert(vec![CertificateDer::from(cert)], PrivatePkcs8KeyDer::from(key).into())
        .ok()?;
    config.ignore_client_order = true;
    config.alpn_protocols = vec![b"http/1.1".to_vec()];
    Some(Certificate { config: Arc::new(config), fingerprint })
}

struct Address {
    ip: Ipv4Addr,
    name: String,
}

/// The IPv4 addresses of this device, without the ones that only lead back to it.
fn addresses() -> Vec<Address> {
    let mut out = Vec::new();
    unsafe {
        let mut list: *mut libc::ifaddrs = std::ptr::null_mut();
        if libc::getifaddrs(&mut list) != 0 {
            return out;
        }
        let mut p = list;
        while let Some(a) = p.as_ref() {
            p = a.ifa_next;
            let up = libc::IFF_UP | libc::IFF_RUNNING;
            let flags = a.ifa_flags as i32;
            if a.ifa_addr.is_null() || flags & up != up || flags & libc::IFF_LOOPBACK != 0 {
                continue;
            }
            if (*a.ifa_addr).sa_family as i32 != libc::AF_INET {
                continue;
            }
            let sin = a.ifa_addr.cast::<libc::sockaddr_in>().read_unaligned();
            let name = std::ffi::CStr::from_ptr(a.ifa_name).to_string_lossy().into_owned();
            out.push(Address { ip: u32::from_be(sin.sin_addr.s_addr).into(), name });
        }
        libc::freeifaddrs(list);
    }
    out
}

/// The address a phone on the same Wi-Fi most likely reaches.
pub fn best_address() -> Option<Ipv4Addr> {
    addresses().iter().max_by_key(|a| score(a)).map(|a| a.ip)
}

fn score(a: &Address) -> u32 {
    let kind = match a.name.as_str() {
        n if n.starts_with("wl") => 8,
        n if n.starts_with("ap") => 7,
        n if n.starts_with("en") || n.starts_with("eth") => 6,
        // USB network, VPNs, containers.
        n if ["usb", "tun", "tap", "wg", "tailscale", "docker", "veth", "br-"].iter().any(|p| n.starts_with(p)) => 1,
        _ => 3,
    };
    kind * 4
        + if a.ip.is_link_local() {
            0
        } else if a.ip.is_private() {
            2
        } else {
            1
        }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn certificates() {
        let now = EARLIEST + 5;
        let text = make(now).unwrap();
        let c = load(&text, now).unwrap();
        assert_eq!(c.fingerprint.len(), 23);
        assert!(load(&text, now + 700 * DAY).is_some());
        assert!(load(&text, now + 780 * DAY).is_none(), "about to end");
        assert!(load(&text, now - 2 * DAY).is_none(), "made while the clock was wrong");
        for t in ["", "1 2", &text[..text.len() / 2]] {
            assert!(load(t, now).is_none());
        }
    }

    #[test]
    fn best() {
        let a = |ip: &str, name: &str| Address { ip: ip.parse().unwrap(), name: name.into() };
        let list = [a("10.8.0.2", "tun0"), a("172.17.0.1", "docker0"), a("192.168.1.9", "wlan0"), a("10.0.0.3", "eth0")];
        assert_eq!(list.iter().max_by_key(|a| score(a)).unwrap().name, "wlan0");
        assert_eq!(list[..2].iter().chain(&list[3..]).max_by_key(|a| score(a)).unwrap().name, "eth0");
    }
}
