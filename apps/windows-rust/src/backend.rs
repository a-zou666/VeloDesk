use crate::bridge::Bridge;
use std::{
    os::windows::process::CommandExt,
    path::{Path, PathBuf},
    process::{Child, Command, Stdio},
    time::{Duration, Instant},
};
pub struct Backend {
    pub root: PathBuf,
    pub client: PathBuf,
    pub external: bool,
    tray_only: bool,
    child: Option<Child>,
}
impl Backend {
    pub fn new(root: PathBuf, external: Option<&Path>, tray_only: bool) -> Result<Self, String> {
        let programs = std::env::var("ProgramFiles").map_err(|e| e.to_string())?;
        let installed = root.to_string_lossy().to_lowercase().starts_with(
            &(programs.trim_end_matches(['\\', '/']).to_lowercase() + "\\"),
        );
        let client = if let Some(p) = external {
            p.parent().ok_or("window.json 没有父目录")?.to_owned()
        } else {
            if installed {
                PathBuf::from(std::env::var_os("LOCALAPPDATA").ok_or("缺少 LOCALAPPDATA")?)
                    .join("RDPPlus/client")
            } else {
                root.join("client")
            }
        };
        if external.is_none() {
            std::fs::create_dir_all(&client).map_err(|e| e.to_string())?;
            if installed {
                let old = PathBuf::from(std::env::var_os("LOCALAPPDATA").ok_or("缺少 LOCALAPPDATA")?)
                    .join("Programs/RDPPlus/client");
                migrate_profiles(&old, &client)?;
            }
        }
        Ok(Self {
            root,
            client,
            external: external.is_some(),
            tray_only,
            child: None,
        })
    }
    pub fn window_file(&self) -> PathBuf {
        self.client.join("window.json")
    }
    pub fn start(&mut self) -> Result<(), String> {
        if self.external {
            return Err(
                "外部后台由原主程序管理，请从其托盘重新打开；当前预览不重启生产服务".into(),
            );
        }
        if let Some(c) = &mut self.child {
            if c.try_wait().map_err(|e| e.to_string())?.is_none() {
                return Err("后台服务仍在运行，请刷新状态".into());
            }
        }
        let file = self.window_file();
        let previous = match std::fs::read(&file) {
            Ok(v) => Some(v),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => None,
            Err(e) => return Err(e.to_string()),
        };
        let log = std::fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(self.client.join("native-signal.log"))
            .map_err(|e| e.to_string())?;
        let mut command = Command::new(self.root.join("rdpplus-signal.exe"));
        command
            .args(["--desktop", "--session-dir"])
            .arg(&self.client);
        if self.tray_only {
            command.env("RDPPLUS_TRAY_ONLY", "1");
        }
        let public_config = self.root.join("public-server.json");
        if public_config.is_file() {
            command.arg("--public-config").arg(public_config);
        }
        let child = command
            .current_dir(&self.root)
            .env("RDPPLUS_DESKTOP_TRAY", "1")
            .env("RDPPLUS_DESKTOP_PARENT", std::process::id().to_string())
            .creation_flags(0x08000000)
            .stdin(Stdio::null())
            .stdout(Stdio::from(log.try_clone().map_err(|e| e.to_string())?))
            .stderr(Stdio::from(log))
            .spawn()
            .map_err(|e| format!("后台服务启动失败：{e}"))?;
        self.child = Some(child);
        let deadline = Instant::now() + Duration::from_secs(10);
        loop {
            if let Some(code) = self
                .child
                .as_mut()
                .unwrap()
                .try_wait()
                .map_err(|e| e.to_string())?
            {
                return Err(format!(
                    "后台服务已退出（{code}），请查看 native-signal.log"
                ));
            }
            match std::fs::read(&file) {
                Ok(bytes) if previous.as_deref() != Some(bytes.as_slice()) => {
                    Bridge::from_file(&file)?;
                    return Ok(());
                }
                Ok(_) => {}
                Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
                Err(e) => return Err(format!("读取后台状态失败：{e}")),
            }
            if Instant::now() >= deadline {
                return Err("后台服务启动超时（10 秒），请刷新或查看日志".into());
            }
            std::thread::sleep(Duration::from_millis(100));
        }
    }
    fn child_gone(&mut self) -> Result<bool, String> {
        let Some(child) = &mut self.child else { return Ok(true) };
        let Some(status) = child.try_wait().map_err(|e| format!("检查后台进程失败：{e}"))?
            else { return Ok(false) };
        if !status.success() {
            eprintln!("后台退出异常：{status}");
        }
        self.child = None;
        Ok(true)
    }
    pub fn shutdown(&mut self) -> Result<(), String> {
        if self.external || self.child_gone()? {
            return Ok(());
        }
        let request = || {
            let bridge = Bridge::from_file(&self.window_file())?;
            let status = bridge.call(&serde_json::json!({"action":"tray-status"}))?;
            match status["phase"].as_str() {
                Some("connected") => return Err("本机正在被控制，请先停止远程协助再退出。".into()),
                Some("idle" | "sharing") => {}
                _ => return Err("无法确认本机控制状态".into()),
            }
            bridge.call(&serde_json::json!({"action":"shutdown"}))?;
            Ok(())
        };
        if let Err(error) = request() {
            // A missing file or a failed HTTP call alone cannot prove exit.
            if self.child_gone()? {
                eprintln!("后台进程已退出：{error}");
                return Ok(());
            }
            return Err(error);
        }
        let child = self.child.as_mut().expect("checked owned child");
        let code = child.wait().map_err(|e| e.to_string())?;
        self.child = None;
        if !code.success() {
            eprintln!("后台退出异常：{code}");
        }
        Ok(())
    }
}

fn migrate_profiles(old: &Path, client: &Path) -> Result<(), String> {
    for name in ["profile.dat", "server.json", "viewer-prefs.json"] {
        let destination = client.join(name);
        match std::fs::metadata(&destination) {
            Ok(_) => continue,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
            Err(e) => return Err(format!("读取已有 {name} 失败：{e}")),
        }
        let source = old.join(name);
        match std::fs::metadata(&source) {
            Ok(_) => {
                std::fs::copy(&source, &destination)
                    .map_err(|e| format!("迁移 {name} 失败：{e}"))?;
            }
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
            Err(e) => return Err(format!("读取旧版 {name} 失败：{e}")),
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    #[test]
    fn quit_checks_the_owned_process_before_reading_the_bridge() {
        use std::os::windows::process::CommandExt;
        let mut backend = super::Backend {
            root: Default::default(),
            client: std::env::temp_dir().join(format!("missing-bridge-{}", std::process::id())),
            external: false,
            tray_only: true,
            child: None,
        };
        assert!(backend.shutdown().is_ok());
        // Wait for EOF on stdin so the process cannot exit before the first check.
        let child = std::process::Command::new("findstr.exe")
            .arg("unmatched")
            .creation_flags(0x08000000)
            .stdin(std::process::Stdio::piped())
            .spawn().unwrap();
        backend.child = Some(child);
        assert!(backend.shutdown().unwrap_err().contains("读取本地接口"));
        let child = backend.child.as_mut().unwrap();
        drop(child.stdin.take());
        assert!(!child.wait().unwrap().success());
        assert!(backend.shutdown().is_ok());
        assert!(backend.child.is_none());
    }

    #[test]
    fn upgrade_preserves_current_profile_and_imports_missing_preferences() {
        let root = std::env::temp_dir().join(format!("receipt27-upgrade-{}", std::process::id()));
        let old = root.join("old");
        let client = root.join("client");
        std::fs::create_dir_all(&old).unwrap();
        std::fs::create_dir_all(&client).unwrap();
        std::fs::write(old.join("profile.dat"), b"old opaque profile").unwrap();
        std::fs::write(client.join("profile.dat"), b"current opaque profile").unwrap();
        std::fs::write(old.join("viewer-prefs.json"), b"saved devices and preferences").unwrap();
        super::migrate_profiles(&old, &client).unwrap();
        assert_eq!(std::fs::read(client.join("profile.dat")).unwrap(), b"current opaque profile");
        assert_eq!(std::fs::read(client.join("viewer-prefs.json")).unwrap(), b"saved devices and preferences");
        assert_eq!(std::fs::read(old.join("profile.dat")).unwrap(), b"old opaque profile");
    }
}
