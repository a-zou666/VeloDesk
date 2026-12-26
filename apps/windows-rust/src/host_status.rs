use serde::{Deserialize, Serialize};
use serde_json::Value;

/// Status reported by the local desktop bridge for unattended/tray operation.
/// Older bridges omit these fields, so the default is deliberately an explicit
/// disabled and unavailable state instead of pretending the host is ready.
#[derive(Clone, Debug, Default, Deserialize, Serialize, PartialEq)]
pub struct HostStatus {
    #[serde(default, alias = "unattendedEnabled")]
    pub unattended_enabled: bool,
    #[serde(default, alias = "unattendedReady")]
    pub unattended_ready: bool,
    #[serde(default, alias = "serviceInstalled")]
    pub service_installed: bool,
    #[serde(default, alias = "serviceRunning")]
    pub service_running: bool,
    #[serde(default, alias = "hostPhase")]
    pub host_phase: String,
    #[serde(default, alias = "hostError")]
    pub host_error: String,
}

impl HostStatus {
    pub fn from_status(value: &Value) -> Result<Self, String> {
        let source = value
            .get("hostStatus")
            .or_else(|| value.get("host"))
            .filter(|value| value.is_object())
            .unwrap_or(value);
        serde_json::from_value(source.clone()).map_err(|e| format!("无人值守状态无效：{e}"))
    }

    pub fn summary(&self) -> String {
        let mut text = format!(
            "无人值守{} · {} · 服务{} / {} · {}",
            if self.unattended_enabled { "开启" } else { "关闭" },
            if self.unattended_ready { "就绪" } else { "未就绪" },
            if self.service_installed { "已安装" } else { "未安装" },
            if self.service_running { "运行中" } else { "未运行" },
            if self.host_phase.is_empty() { "状态未知" } else { &self.host_phase },
        );
        if !self.host_error.is_empty() {
            text.push_str(" · ");
            text.push_str(&self.host_error);
        }
        text
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_camel_case_bridge_status() {
        let status = HostStatus::from_status(&serde_json::json!({
            "hostStatus": {
                "unattendedEnabled": true,
                "unattendedReady": true,
                "serviceInstalled": true,
                "serviceRunning": true,
                "hostPhase": "ready"
            }
        })).unwrap();
        assert!(status.unattended_ready);
        assert_eq!(status.host_phase, "ready");
        assert_eq!(status.summary(), "无人值守开启 · 就绪 · 服务已安装 / 运行中 · ready");
    }

    #[test]
    fn missing_fields_are_safe_and_actionable() {
        let status = HostStatus::from_status(&serde_json::json!({"version": "old"})).unwrap();
        assert!(!status.unattended_enabled);
        assert!(status.summary().contains("无人值守关闭"));
        assert!(HostStatus::from_status(&serde_json::json!({"serviceInstalled": 1})).is_err());
    }
}
