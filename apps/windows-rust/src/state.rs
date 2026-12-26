use crate::bridge::Bridge;
use crate::host_status::HostStatus;
use serde::{Deserialize, Serialize};
use serde_json::Value;

#[derive(Clone, Deserialize, Serialize, PartialEq)]
pub struct Saved {
    pub id: String,
    pub name: String,
    pub grant: String,
}
#[derive(Clone, Deserialize, Serialize, PartialEq)]
pub struct Device {
    pub id: String,
    pub name: String,
    pub online: bool,
    #[serde(rename = "lastSeen")]
    pub last_seen: Option<i64>,
}
#[derive(Clone, Deserialize, Serialize, PartialEq)]
pub struct Info {
    pub device: Option<String>,
    pub code: Option<String>,
    pub expires: Option<i64>,
    pub qr: bool,
}
#[derive(Clone, Deserialize, Serialize, PartialEq)]
pub struct Status {
    pub username: String,
    pub sharing: bool,
    pub device: String,
    pub configured: bool,
    #[serde(default)]
    pub server: String,
    #[serde(default)]
    pub pin: String,
    pub saved: Vec<Saved>,
    pub failure: String,
    pub version: String,
    #[serde(rename = "logDir")]
    pub log_dir: String,
    #[serde(rename = "canShare")]
    pub can_share: bool,
    pub phase: Option<String>,
    pub info: Option<Info>,
    pub controller: Option<Value>,
}
#[derive(Clone, Deserialize, Serialize, PartialEq)]
pub struct Recent {
    pub device: String,
    pub name: String,
    pub at: i64,
}
#[derive(Clone, Deserialize, Serialize, PartialEq)]
pub struct Prefs {
    pub quality: String,
    pub network: String,
    pub recent: Option<Vec<Recent>>,
}
#[derive(Clone, Deserialize, Serialize, PartialEq)]
pub struct Snapshot {
    pub status: Status,
    #[serde(default)]
    pub host: HostStatus,
    pub prefs: Prefs,
    pub devices: Option<Vec<Device>>,
    pub devices_error: Option<String>,
    pub holder_revoke: Option<bool>,
    pub grants: Option<Vec<Grant>>,
    pub grants_error: Option<String>,
}

pub fn fetch(bridge: &Bridge) -> Result<Snapshot, String> {
    fetch_refresh(bridge, None, true, true)
}

fn partial_host(mut local: HostStatus, verified: &HostStatus) -> HostStatus {
    // A local failure can take readiness away immediately. Only a fresh
    // unattended-status check can restore it or clear a remote error.
    local.unattended_ready &= verified.unattended_ready && local.unattended_enabled;
    if !verified.host_error.is_empty() {
        if local.host_error.is_empty() || verified.host_error.starts_with(&local.host_error) {
            local.host_error.clone_from(&verified.host_error);
        } else if !local.host_error.contains(&verified.host_error) {
            local.host_error.push('\n');
            local.host_error.push_str(&verified.host_error);
        }
    }
    local
}

pub fn fetch_refresh(
    bridge: &Bridge, previous: Option<&Snapshot>, full: bool, verify_host: bool,
) -> Result<Snapshot, String> {
    let deadline = std::time::Instant::now() + std::time::Duration::from_secs(10);
    let call = |v: &Value| bridge.call_until(v, deadline);
    let status_value = call(&serde_json::json!({"action":"status"}))?;
    let supports_unattended = status_value.get("unattendedEnabled").is_some();
    let local = HostStatus::from_status(&status_value)?;
    let status: Status = serde_json::from_value(status_value)
        .map_err(|e| format!("status 字段不完整：{e}"))?;
    let cached = previous.filter(|old| !full && old.status.username == status.username
        && old.status.device == status.device && old.status.server == status.server
        && old.status.pin == status.pin && old.status.configured == status.configured);
    let host = if supports_unattended && (verify_host || cached.is_none()) {
        HostStatus::from_status(&call(&serde_json::json!({"action":"unattended-status"}))?)?
    } else if let Some(old) = cached {
        partial_host(local, &old.host)
    } else {
        local
    };
    if let Some(old) = cached {
        return Ok(Snapshot { status, host, ..old.clone() });
    }
    let prefs: Prefs = serde_json::from_value(call(&serde_json::json!({"action":"prefs"}))?)
        .map_err(|e| format!("prefs 字段不完整：{e}"))?;
    let (devices, devices_error, holder_revoke) = if status.username.is_empty() {
        (None, None, None)
    } else {
        let result = call(&serde_json::json!({"action":"devices"})).and_then(|v| {
            serde_json::from_value::<Vec<Device>>(v["devices"].clone())
                .map_err(|e| format!("devices 字段不完整：{e}"))
        });
        let (devices, error) = match result {
            Ok(mut v) => { v.sort_by(|a,b|a.id.cmp(&b.id));(Some(v), None) },
            Err(e) => (None, Some(e)),
        };
        // Capability query failure is visible and never treated as support.
        match call(&serde_json::json!({"action":"grant-capabilities"})) {
            Ok(v) => (devices, error, v["holderRevoke"].as_bool()),
            Err(e) => (
                devices,
                Some(match error {
                    Some(old) => format!("{old}；授权能力：{e}"),
                    None => format!("授权能力：{e}"),
                }),
                None,
            ),
        }
    };
    let (grants,grants_error)=if !status.username.is_empty()&&!status.device.is_empty() {
        match call(&serde_json::json!({"action":"grants"})).and_then(|v|serde_json::from_value::<Vec<Grant>>(v["grants"].clone()).map_err(|e|format!("授权字段不完整：{e}"))) {
            Ok(mut items)=>{items.sort_by(|a,b|a.id.cmp(&b.id));(Some(items),None)},Err(e)=>(None,Some(e)),
        }
    } else {(None,None)};
    Ok(Snapshot {
        status,
        host,
        prefs,
        devices,
        devices_error,
        holder_revoke,
        grants,
        grants_error,
    })
}
pub fn online_state(
    id: &str,
    local: &str,
    devices: Option<&[Device]>,
) -> (&'static str, bool, bool) {
    if !local.is_empty() && id == local {
        return ("本机", false, true);
    }
    match devices.and_then(|items| items.iter().find(|d| d.id == id)) {
        Some(d) if d.online => ("在线", true, false),
        Some(_) => ("离线", false, false),
        None => ("未获取", false, false),
    }
}
pub fn online_count(local: &str, devices: Option<&[Device]>) -> usize {
    match devices {
        Some(d) => d.iter().filter(|d| d.online && d.id != local).count(),
        None => 0,
    }
}
pub fn countdown(expires: i64, now: i64) -> String {
    let t = (expires - now).max(0);
    format!("{:02}:{:02} 后更换", t / 60, t % 60)
}
pub fn date(t: Option<i64>) -> String {
    match t
        .filter(|v| *v > 0)
        .and_then(|v| chrono::DateTime::from_timestamp(v, 0))
    {
        Some(v) => v
            .with_timezone(&chrono::Local)
            .format("%m-%d %H:%M")
            .to_string(),
        None => "未记录".into(),
    }
}
pub fn group(s: &str) -> String {
    s.chars()
        .filter(|c| c.is_ascii_digit())
        .collect::<Vec<_>>()
        .chunks(3)
        .map(|c| c.iter().collect::<String>())
        .collect::<Vec<_>>()
        .join(" ")
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn local_poll_cannot_promote_readiness_or_erase_registry_errors() {
        let local = HostStatus {
            unattended_enabled: true, unattended_ready: true, service_running: true,
            ..Default::default()
        };
        let remote = HostStatus {
            unattended_ready: false, host_error: "registry unavailable".into(), ..local.clone()
        };
        let next = partial_host(local.clone(), &remote);
        assert!(!next.unattended_ready);
        assert_eq!(next.host_error, remote.host_error);
        assert_eq!(partial_host(local.clone(), &next), next);
        assert!(!partial_host(local.clone(), &HostStatus::default()).unattended_ready);
        let offline = partial_host(HostStatus::default(), &local);
        assert!(!offline.unattended_ready && !offline.service_running);
        assert!(partial_host(local.clone(), &local).unattended_ready);
    }
    #[test]
    fn saved_and_owned_share_online_truth() {
        let d = vec![
            Device {
                id: "1".into(),
                name: "local".into(),
                online: true,
                last_seen: None,
            },
            Device {
                id: "2".into(),
                name: "remote".into(),
                online: true,
                last_seen: None,
            },
            Device {
                id: "3".into(),
                name: "off".into(),
                online: false,
                last_seen: None,
            },
        ];
        assert_eq!(online_count("1", Some(&d)), 1);
        assert_eq!(online_state("1", "1", Some(&d)), ("本机", false, true));
        assert_eq!(online_state("3", "1", Some(&d)), ("离线", false, false));
        assert_eq!(online_state("4", "1", Some(&d)), ("未获取", false, false));
        assert_eq!(online_state("2", "1", None), ("未获取", false, false));
    }
    #[test]
    fn countdown_and_absent_timestamps() {
        assert_eq!(countdown(552, 0), "09:12 后更换");
        assert_eq!(countdown(60, 0), "01:00 后更换");
        assert_eq!(countdown(0, 9), "00:00 后更换");
        assert_eq!(date(None), "未记录");
    }
}

#[derive(Clone, Deserialize, Serialize, PartialEq)]
pub struct Grant {
    pub kind: Option<String>,
    pub id: String,
    pub name: String,
    pub expires: Option<i64>,
    #[serde(rename = "lastConnected")]
    pub last_connected: Option<i64>,
}

pub fn valid_grants(items:Option<&[Grant]>,now:i64)->Vec<&Grant> {
    items.unwrap_or(&[]).iter().filter(|g|g.expires.is_some_and(|t|t>now)).collect()
}
pub fn grant_detail(g:&Grant,now:i64)->String {
    let kind=match g.kind.as_deref(){Some("android")=>"Android",Some("windows")=>"Windows",Some("browser")=>"浏览器",_=>"设备类型未记录"};
    let expires=g.expires.expect("valid grant has expiry");let authorized=expires-90*86400;
    format!("{kind} · 授权时间：{}\n上次连接：{} · 剩余 {} 天",date(Some(authorized)),date(g.last_connected),((expires-now+86399)/86400).max(0))
}
#[cfg(test)] mod trusted_tests {
    use super::*;
    fn grant(id:&str,t:i64)->Grant{Grant{id:id.into(),name:"电脑".into(),kind:Some("windows".into()),expires:Some(t),last_connected:None}}
    #[test] fn zero_one_many_and_expiry(){let all=vec![grant("a",100),grant("b",200)];assert_eq!(valid_grants(None,0).len(),0);assert_eq!(valid_grants(Some(&all[..1]),0).len(),1);assert_eq!(valid_grants(Some(&all),0).len(),2);assert_eq!(valid_grants(Some(&all),100).len(),1);assert!(valid_grants(Some(&all),200).is_empty());}
    #[test] fn fixed_duration_dates_and_last_connection(){let text=grant_detail(&grant("a",2_000_000_000),1_999_900_000);assert!(text.contains("授权时间")&&text.contains("上次连接：未记录")&&text.contains("剩余 2 天"));}
}
