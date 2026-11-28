use serde_json::Value;
use std::{
    io::{Read, Write},
    net::{SocketAddr, TcpStream},
    path::{Path, PathBuf},
    time::{Duration, Instant},
};

// A deliberately narrow loopback transport. No DNS, proxy or redirect support.
#[derive(Clone)]
pub struct Bridge {
    port: u16,
    token: String,
    pub source_directory: Option<PathBuf>,
}
impl Bridge {
    pub fn from_file(path: &Path) -> Result<Self, String> {
        let b = std::fs::read(path).map_err(|e| format!("读取本地接口状态失败：{e}"))?;
        let v: Value = serde_json::from_slice(&b).map_err(|_| "本地接口状态格式无效")?;
        let mut bridge = Self::parse(v["url"].as_str().ok_or("本地接口缺少 url")?)?;
        bridge.source_directory = Some(path.parent().ok_or("本地接口缺少目录")?.to_owned());
        Ok(bridge)
    }
    pub fn parse(url: &str) -> Result<Self, String> {
        let suffix = url
            .strip_prefix("http://127.0.0.1:")
            .ok_or("本地接口必须是 127.0.0.1 HTTP 地址")?;
        let (port, token) = suffix.split_once("/#").ok_or("本地接口地址格式无效")?;
        if port.is_empty()
            || !port.bytes().all(|b| b.is_ascii_digit())
            || token.len() != 43
            || !token
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
        {
            return Err("本地接口地址格式无效".into());
        }
        let port = port.parse::<u16>().map_err(|_| "本地接口端口无效")?;
        if port == 0 {
            return Err("本地接口端口无效".into());
        }
        Ok(Self {
            port,
            token: token.into(),
            source_directory: None,
        })
    }
    pub fn call(&self, body: &Value) -> Result<Value, String> {
        let action = body["action"].as_str().ok_or("请求缺少 action")?;
        let seconds = if ["login", "register", "logout"].contains(&action) {
            15
        } else {
            55
        };
        self.call_until(body, Instant::now() + Duration::from_secs(seconds))
    }
    pub fn call_until(&self, body: &Value, deadline: Instant) -> Result<Value, String> {
        let action = body["action"].as_str().ok_or("请求缺少 action")?;
        let label = match action {
            "login" => "登录",
            "register" => "注册",
            "logout" => "退出登录",
            _ => "读取本机状态",
        };
        let remaining = || {
            deadline
                .checked_duration_since(Instant::now())
                .ok_or_else(|| format!("{label}超时，请重试"))
        };
        let io_error = |e: std::io::Error| {
            if [std::io::ErrorKind::TimedOut, std::io::ErrorKind::WouldBlock].contains(&e.kind()) {
                format!("{label}超时，请重试")
            } else if e.kind() == std::io::ErrorKind::ConnectionRefused {
                "后台服务未运行".into()
            } else {
                format!("网络不可用：{e}")
            }
        };
        let origin = format!("http://127.0.0.1:{}", self.port);
        let data = serde_json::to_vec(body).map_err(|e| e.to_string())?;
        let addr = SocketAddr::from(([127, 0, 0, 1], self.port));
        let mut stream =
            TcpStream::connect_timeout(&addr, remaining()?.min(Duration::from_secs(5)))
                .map_err(io_error)?;
        stream
            .set_read_timeout(Some(remaining()?))
            .map_err(|e| e.to_string())?;
        stream
            .set_write_timeout(Some(remaining()?))
            .map_err(|e| e.to_string())?;
        let head = format!(
            "POST /api HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nOrigin: {origin}\r\nAuthorization: Bearer {}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
            self.port,
            self.token,
            data.len()
        );
        stream
            .write_all(head.as_bytes())
            .and_then(|_| stream.write_all(&data))
            .map_err(|e| format!("本地请求发送失败：{e}"))?;
        let mut reply = Vec::new();
        let mut buffer = [0u8; 8192];
        loop {
            stream
                .set_read_timeout(Some(remaining()?))
                .map_err(io_error)?;
            let n = stream.read(&mut buffer).map_err(io_error)?;
            if n == 0 {
                break;
            }
            reply.extend_from_slice(&buffer[..n]);
            if reply.len() > 4 * 1024 * 1024 {
                return Err("本地响应超过 4 MiB".into());
            }
        }
        if reply.len() > 4 * 1024 * 1024 {
            return Err("本地响应超过 4 MiB".into());
        }
        parse_reply(&reply).map_err(|e| auth_error(action,&e))
    }
}
fn auth_error(action: &str, error: &str) -> String {
    if !["login","register","logout"].contains(&action) { return error.into(); }
    if error.contains("无法连接设备服务") { return "网络不可用，请检查网络后重试".into(); }
    if let Some((body, suffix))=error.rsplit_once(" (") {
        if let Some(code)=suffix.strip_suffix(')').and_then(|s|s.parse::<u16>().ok()) {
            if code>=500 { return format!("服务器异常（HTTP {code}），请重试"); }
            if code==401 {return if action=="login" {"账号或密码错误"}else{"登录状态已失效，请重新登录"}.into();}
            if let Ok(value)=serde_json::from_str::<Value>(body) {
                if let Some(reason)=value["error"].as_str(){return reason.into();}
            }
            return body.trim().into();
        }
    }
    error.into()
}
fn parse_reply(reply: &[u8]) -> Result<Value, String> {
    let n = reply
        .windows(4)
        .position(|w| w == b"\r\n\r\n")
        .ok_or("本地响应缺少 HTTP 头")?;
    let head = std::str::from_utf8(&reply[..n]).map_err(|_| "HTTP 头无效")?;
    let code = head
        .lines()
        .next()
        .ok_or("缺少状态行")?
        .split_whitespace()
        .nth(1)
        .ok_or("缺少状态码")?
        .parse::<u16>()
        .map_err(|_| "状态码无效")?;
    let mut body = reply[n + 4..].to_vec();
    if head
        .lines()
        .any(|s| s.eq_ignore_ascii_case("Transfer-Encoding: chunked"))
    {
        let mut rest = body.as_slice();
        let mut decoded = Vec::new();
        loop {
            let n = rest
                .windows(2)
                .position(|s| s == b"\r\n")
                .ok_or("分块响应无效")?;
            let len = usize::from_str_radix(
                std::str::from_utf8(&rest[..n]).map_err(|_| "分块长度无效")?,
                16,
            )
            .map_err(|_| "分块长度无效")?;
            rest = &rest[n + 2..];
            if len == 0 {
                break;
            }
            if rest.len() < len + 2 || &rest[len..len + 2] != b"\r\n" {
                return Err("分块响应被截断".into());
            }
            decoded.extend_from_slice(&rest[..len]);
            rest = &rest[len + 2..];
        }
        body = decoded;
    } else if let Some(line) = head
        .lines()
        .find(|s| s.to_ascii_lowercase().starts_with("content-length:"))
    {
        let len = line
            .split_once(':')
            .ok_or("长度头无效")?
            .1
            .trim()
            .parse::<usize>()
            .map_err(|_| "长度头无效")?;
        if len != body.len() {
            return Err("本地响应被截断".into());
        }
    }
    if (300..400).contains(&code) {
        return Err(format!("本地接口拒绝重定向（HTTP {code}）"));
    }
    if code >= 500 {
        return Err(format!("服务器异常（HTTP {code}），请重试"));
    }
    let v: Value =
        serde_json::from_slice(&body).map_err(|_| format!("本地接口返回非 JSON（HTTP {code}）"))?;
    if code != 200 {
        return Err(match v["error"].as_str() {
            Some(e) => e.into(),
            None => format!("本地接口 HTTP {code}"),
        });
    }
    Ok(v)
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn upstream_auth_errors_use_user_facing_reasons() {
        assert_eq!(auth_error("login","账号或密码不正确\n (401)"),"账号或密码错误");
        assert!(auth_error("register","internal failure (503)").contains("服务器异常"));
        assert!(auth_error("login","无法连接设备服务").contains("网络不可用"));
        assert_eq!(auth_error("register",r#"{"error":"账号已存在"} (409)"#),"账号已存在");
        assert_eq!(auth_error("login","登录超时，请重试"),"登录超时，请重试");
    }
    #[test]
    fn loopback_capability_boundary() {
        let t = "a".repeat(43);
        assert!(Bridge::parse(&format!("http://127.0.0.1:1234/#{t}")).is_ok());
        for prefix in [
            "https://127.0.0.1:1234",
            "http://localhost:1234",
            "http://127.0.0.1:0",
            "http://user@127.0.0.1:1234",
            "http://127.0.0.1:1234/api",
            "http://127.0.0.1:1234?x=1",
        ] {
            assert!(Bridge::parse(&format!("{prefix}/#{t}")).is_err());
        }
    }
    #[test]
    fn never_follow_redirect_or_accept_truncation() {
        assert!(
            parse_reply(b"HTTP/1.1 302 Found\r\nLocation: http://example.com\r\n\r\n{}").is_err()
        );
        assert!(parse_reply(b"HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\n{}").is_err());
        assert_eq!(
            parse_reply(
                b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n"
            )
            .unwrap(),
            serde_json::json!({})
        );
    }
}
