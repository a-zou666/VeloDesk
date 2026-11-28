use crate::{Result, Workbench, save_png};
use serde_json::json;
use slint::ComponentHandle;
use std::{path::PathBuf, time::Instant};
pub struct Checks {
    pub auth: Option<String>,
    pub report: Option<PathBuf>,
    pub step: u32,
    pub started: Instant,
    pub loading: bool,
    pub change_window: bool,
    pub initial: Option<crate::native::Placement>,
}
impl Checks {
    pub fn tick(&mut self, u: &Workbench) -> Result<bool> {
        if self.report.is_none() {
            return Ok(false);
        }
        if self.change_window && self.step == 0 && self.started.elapsed().as_millis() > 800 {
            self.initial = crate::native::placement(u);
            u.window().set_size(slint::LogicalSize::new(960., 620.));
            u.window()
                .set_position(slint::PhysicalPosition::new(80, 70));
            self.step = 1;
        }
        if let Some(case) = &self.auth {
            if self.step == 0 && u.get_ready() && !u.get_busy() {
                u.set_modal("account".into());
                u.set_username("测试账号".into());
                u.set_password("fixture-password".into());
                u.invoke_command("login".into(), "".into());
                self.step = 1;
            }
            if self.step == 1 && u.get_busy() {
                if u.get_action_label() != "登录中…" {
                    return Err("登录按钮未进入加载态".into());
                }
                self.loading = true;
                u.invoke_command("login".into(), "".into());
                let path = self.report.as_ref().unwrap().with_file_name("loading.png");
                save_png(
                    &path,
                    u.window().take_snapshot().map_err(|e| e.to_string())?,
                )?;
                self.step = 2;
            }
            if self.step == 2 && !u.get_busy() {
                let error = u.get_modal_error().to_string();
                let passed = match case.as_str() {
                    "success" => {
                        u.get_account() == "测试账号"
                            && u.get_modal().is_empty()
                            && u.get_status_text().contains("测试账号")
                    }
                    "invalid" => error.contains("账号或密码错误"),
                    "server" => error.contains("服务器异常"),
                    "timeout" => error.contains("超时"),
                    _ => false,
                };
                if !passed {
                    return Err(format!("登录结果未符合 {case}：{error}"));
                }
                self.write(u)?;
                return Ok(true);
            }
        } else if self.started.elapsed().as_secs() >= 3 && !u.get_busy()
            && (u.get_ready() || u.get_status_text().starts_with("无法连接服务")) {
            self.write(u)?;
            return Ok(true);
        }
        if self.started.elapsed().as_secs() > 28 {
            return Err("交互检查超时".into());
        }
        Ok(false)
    }
    pub fn write(&self, u: &Workbench) -> Result<()> {
        let report = json!({"passed":true,"loading":self.loading,"busy":u.get_busy(),"account":u.get_account().as_str(),"device":u.get_my_device().as_str(),"has_device":u.get_has_device(),"status":u.get_status_text().as_str(),"modal":u.get_modal().as_str(),"error":u.get_modal_error().as_str(),"backend_missing":u.get_backend_missing(),"admin":u.get_admin(),"initial_placement":self.initial,"placement":crate::native::placement(u),"duration_ms":self.started.elapsed().as_millis()});
        std::fs::write(
            self.report.as_ref().unwrap(),
            serde_json::to_vec_pretty(&report).map_err(|e| e.to_string())?,
        )
        .map_err(|e| e.to_string())
    }
}
