use serde_json::Value;
use std::{
    io::{Read, Write},
    net::{SocketAddr, TcpStream},
    path::{Path, PathBuf},
    time::{Duration, Instant},
};

fn classify_io_error(label: &str, error: std::io::Error) -> String {
    if [std::io::ErrorKind::TimedOut, std::io::ErrorKind::WouldBlock].contains(&error.kind()) {
        format!("{label}超时，请重试")
    } else if error.kind() == std::io::ErrorKind::ConnectionRefused {
        "后台服务未运行".into()
    } else {
        format!("网络不可用：{error}")
    }
}

fn decode_chunked_body(body: &[u8]) -> Result<Option<(Vec<u8>, usize)>, String> {
    let mut offset = 0;
    let mut decoded = Vec::new();
    loop {
        let Some(line_end) = body[offset..].windows(2).position(|s| s == b"\r\n") else {
            return Ok(None);
        };
        let line_end = offset + line_end;
        let size_text = std::str::from_utf8(&body[offset..line_end])
            .map_err(|_| "分块长度无效")?
            .split(';')
            .next()
            .unwrap_or_default()
            .trim();
        let size = usize::from_str_radix(size_text, 16).map_err(|_| "分块长度无效")?;
        offset = line_end + 2;
        if size == 0 {
            if body.len() < offset + 2 {
                return Ok(None);
            }
            if &body[offset..offset + 2] == b"\r\n" {
                return Ok(Some((decoded, offset + 2)));
            }
            let Some(trailer_end) = body[offset..].windows(4).position(|s| s == b"\r\n\r\n") else {
                return Ok(None);
            };
            return Ok(Some((decoded, offset + trailer_end + 4)));
        }
        if body.len() < offset + size + 2 {
            return Ok(None);
        }
        if &body[offset + size..offset + size + 2] != b"\r\n" {
            return Err("分块响应无效".into());
        }
        decoded.extend_from_slice(&body[offset..offset + size]);
        if decoded.len() > 4 * 1024 * 1024 {
            return Err("本地响应超过 4 MiB".into());
        }
        offset += size + 2;
    }
}

fn read_framed_reply(
    stream: &mut TcpStream,
    deadline: Instant,
    label: &str,
) -> Result<Vec<u8>, String> {
    let mut reply = Vec::new();
    let mut buffer = [0u8; 8192];
    let header_end = loop {
        if reply.len() > 4 * 1024 * 1024 {
            return Err("本地响应超过 4 MiB".into());
        }
        if let Some(n) = reply.windows(4).position(|w| w == b"\r\n\r\n") {
            break n + 4;
        }
        let timeout = deadline
            .checked_duration_since(Instant::now())
            .ok_or_else(|| format!("{label}超时，请重试"))?;
        stream
            .set_read_timeout(Some(timeout))
            .map_err(|e| classify_io_error(label, e))?;
        let n = stream.read(&mut buffer).map_err(|e| classify_io_error(label, e))?;
        if n == 0 {
            return Err("本地响应缺少 HTTP 头".into());
        }
        reply.extend_from_slice(&buffer[..n]);
    };
    let head = std::str::from_utf8(&reply[..header_end - 4]).map_err(|_| "HTTP 头无效")?;
    let chunked = head.lines().any(|line| {
        line.split_once(':')
            .is_some_and(|(name, value)| {
                name.eq_ignore_ascii_case("Transfer-Encoding")
                    && value.split(',').any(|part| part.trim().eq_ignore_ascii_case("chunked"))
            })
    });
    let content_length = head.lines().find_map(|line| {
        let (name, value) = line.split_once(':')?;
        name.eq_ignore_ascii_case("Content-Length").then(|| value.trim().parse::<usize>().ok()).flatten()
    });
    let mut body = reply.split_off(header_end);
    if chunked {
        loop {
            if let Some((_decoded, consumed)) = decode_chunked_body(&body)? {
                let mut framed = reply;
                // Keep the original framing for parse_reply, which also
                // validates the terminator and trailer boundary.
                framed.extend_from_slice(&body[..consumed]);
                return Ok(framed);
            }
            if body.len() > 4 * 1024 * 1024 {
                return Err("本地响应超过 4 MiB".into());
            }
            let timeout = deadline
                .checked_duration_since(Instant::now())
                .ok_or_else(|| format!("{label}超时，请重试"))?;
            stream
                .set_read_timeout(Some(timeout))
                .map_err(|e| classify_io_error(label, e))?;
            let n = stream.read(&mut buffer).map_err(|e| classify_io_error(label, e))?;
            if n == 0 {
                return Err("分块响应被截断".into());
            }
            body.extend_from_slice(&buffer[..n]);
        }
    }
    if let Some(length) = content_length {
        if length > 4 * 1024 * 1024 {
            return Err("本地响应超过 4 MiB".into());
        }
        while body.len() < length {
            let timeout = deadline
                .checked_duration_since(Instant::now())
                .ok_or_else(|| format!("{label}超时，请重试"))?;
            stream
                .set_read_timeout(Some(timeout))
                .map_err(|e| classify_io_error(label, e))?;
            let n = stream.read(&mut buffer).map_err(|e| classify_io_error(label, e))?;
            if n == 0 {
                return Err("本地响应被截断".into());
            }
            body.extend_from_slice(&buffer[..n]);
        }
        body.truncate(length);
        let mut framed = reply;
        framed.extend_from_slice(&body);
        return Ok(framed);
    }
    loop {
        let timeout = deadline
            .checked_duration_since(Instant::now())
            .ok_or_else(|| format!("{label}超时，请重试"))?;
        stream
            .set_read_timeout(Some(timeout))
            .map_err(|e| classify_io_error(label, e))?;
        let n = stream.read(&mut buffer).map_err(|e| classify_io_error(label, e))?;
        if n == 0 {
            break;
        }
        body.extend_from_slice(&buffer[..n]);
        if body.len() > 4 * 1024 * 1024 {
            return Err("本地响应超过 4 MiB".into());
        }
    }
    let mut framed = reply;
    framed.extend_from_slice(&body);
    Ok(framed)
}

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
    pub fn owner_connect(&self, device: &str) -> Result<Value, String> {
        let mut request = serde_json::json!({"action":"owner-connect", "device":device});
        let mut info = match self.call(&request) {
            // Older desktop bridges name the registry owner-connect adapter
            // "owned". Only negotiate a spelling on explicit unknown action.
            Err(e) if e == "未知操作" => {
                request["action"] = "owned".into();
                self.call(&request)?
            }
            result => result?,
        };
        if !info.is_object() { return Err("连接响应无效".into()); }
        info["ownerDevice"] = device.into();
        Ok(info)
    }
    pub fn signal(&self, request: &Value) -> Result<Value, String> {
        if request["action"] != "resume-connect" { return self.call(request); }
        match self.call(request) {
            Err(e) if e == "未知操作"
                && request.get("device").is_none()
                && request.get("grant").is_none()
                && request.get("qualityChange").and_then(Value::as_bool) != Some(true) => {
                // Older pairing handles have no admission ticket. Never
                // replay a consumed owner ticket as a fresh connection.
                self.call(&serde_json::json!({"action":"reconnect","handle":request["handle"]}))
            }
            result => result,
        }
    }
    pub fn call(&self, body: &Value) -> Result<Value, String> {
        let action = body["action"].as_str().ok_or("请求缺少 action")?;
        let seconds = if ["login", "register", "logout"].contains(&action) {
            15
        } else if matches!(action, "answer" | "offer" | "resume-connect") {
            10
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
            "owner-connect" => "连接同账号设备",
            "resume-connect" => "恢复会话",
            "offer" | "answer" => "信令请求",
            _ => "读取本机状态",
        };
        let remaining = || {
            deadline
                .checked_duration_since(Instant::now())
                .ok_or_else(|| format!("{label}超时，请重试"))
        };
        let origin = format!("http://127.0.0.1:{}", self.port);
        let data = serde_json::to_vec(body).map_err(|e| e.to_string())?;
        let addr = SocketAddr::from(([127, 0, 0, 1], self.port));
        let mut stream =
            TcpStream::connect_timeout(&addr, remaining()?.min(Duration::from_secs(5)))
                .map_err(|e| classify_io_error(label, e))?;
        stream
            .set_read_timeout(Some(remaining()?))
            .map_err(|e| classify_io_error(label, e))?;
        stream
            .set_write_timeout(Some(remaining()?))
            .map_err(|e| classify_io_error(label, e))?;
        let headers = session_headers(body)?;
        let head = format!(
            "POST /api HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nOrigin: {origin}\r\nAuthorization: Bearer {}\r\n{headers}Content-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
            self.port,
            self.token,
            data.len()
        );
        stream
            .write_all(head.as_bytes())
            .and_then(|_| stream.write_all(&data))
            .map_err(|e| format!("本地请求发送失败：{}", classify_io_error(label, e)))?;
        let reply = read_framed_reply(&mut stream, deadline, label)?;
        parse_reply(&reply).map_err(|e| auth_error(action,&e))
    }
}
// The Go desktop bridge owns pinned HTTPS and may retain admission entirely
// behind the handle. Forward only the two defined headers, never arbitrary JSON.
fn session_headers(body: &Value) -> Result<String, String> {
    let action = body["action"].as_str().ok_or("请求缺少 action")?;
    let mut headers = String::new();
    if matches!(action, "offer" | "answer" | "disconnect") {
        if let Some(ticket) = body.get("accessTicket") {
            let ticket = ticket.as_str().ok_or("准入凭证格式无效")?;
            if ticket.is_empty() || ticket.len() > 4096 || !ticket.bytes().all(|b| b.is_ascii_graphic()) {
                return Err("准入凭证无效".into());
            }
            headers.push_str(&format!("X-VeloDesk-Access: {ticket}\r\n"));
        }
        if action == "answer" {
            headers.push_str("Prefer: wait=5\r\n");
        }
    }
    Ok(headers)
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
    if head.lines().any(|s| {
        s.split_once(':').is_some_and(|(name, value)| {
            name.eq_ignore_ascii_case("Transfer-Encoding")
                && value.split(',').any(|part| part.trim().eq_ignore_ascii_case("chunked"))
        })
    })
    {
        body = decode_chunked_body(&body)?
            .ok_or("分块响应被截断")?
            .0;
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
    if matches!(code, 401 | 403 | 404 | 409 | 410) {
        return Err(format!("会话请求被拒绝 (HTTP {code})"));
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
    if v["ok"].as_bool() == Some(false) {
        return Err(v["error"]
            .as_str()
            .map(str::to_owned)
            .unwrap_or_else(|| "本地接口未确认操作成功".into()));
    }
    Ok(v)
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn quality_change_never_deletes_a_legacy_exchange() {
        use std::io::{BufRead, BufReader};
        let server = std::net::TcpListener::bind(("127.0.0.1", 0)).unwrap();
        let bridge = Bridge::parse(&format!("http://127.0.0.1:{}/#{}",
            server.local_addr().unwrap().port(), "x".repeat(43))).unwrap();
        let worker = std::thread::spawn(move || {
            let (mut stream, _) = server.accept().unwrap();
            drop(server);
            let mut reader = BufReader::new(&stream);
            let mut headers = String::new();
            while !headers.ends_with("\r\n\r\n") {
                assert_ne!(reader.read_line(&mut headers).unwrap(), 0);
            }
            let len = headers.lines().find_map(|h| h.strip_prefix("Content-Length: ")).unwrap();
            let mut data = vec![0; len.parse().unwrap()];
            reader.read_exact(&mut data).unwrap();
            assert_eq!(serde_json::from_slice::<Value>(&data).unwrap(),
                serde_json::json!({"action":"resume-connect","handle":"opaque","qualityChange":true}));
            let reply = r#"{"error":"未知操作"}"#;
            write!(stream, "HTTP/1.1 400 Bad Request\r\nContent-Length: {}\r\n\r\n{reply}", reply.len()).unwrap();
        });
        let request = serde_json::json!({"action":"resume-connect","handle":"opaque","qualityChange":true});
        assert_eq!(bridge.signal(&request).unwrap_err(), "未知操作");
        worker.join().unwrap();
    }

    #[test]
    fn owner_admission_and_resume_use_the_same_handle() {
        use std::io::{BufRead, BufReader};
        let server = std::net::TcpListener::bind(("127.0.0.1", 0)).unwrap();
        let bridge = Bridge::parse(&format!("http://127.0.0.1:{}/#{}",
            server.local_addr().unwrap().port(), "x".repeat(43))).unwrap();
        let worker = std::thread::spawn(move || {
            for expected in ["owner-connect", "offer", "answer", "resume-connect", "offer"] {
                let (mut stream, _) = server.accept().unwrap();
                let mut reader = BufReader::new(&stream);
                let mut headers = String::new();
                while !headers.ends_with("\r\n\r\n") {
                    assert_ne!(reader.read_line(&mut headers).unwrap(), 0);
                }
                let len = headers.lines().find_map(|h| h.strip_prefix("Content-Length: ")).unwrap();
                let mut data = vec![0; len.parse().unwrap()];
                reader.read_exact(&mut data).unwrap();
                let req: Value = serde_json::from_slice(&data).unwrap();
                assert_eq!(req["action"], expected);
                if expected != "owner-connect" { assert_eq!(req["handle"], "channel"); }
                assert_eq!(headers.contains("Prefer: wait=5\r\n"), expected == "answer");
                if matches!(expected, "offer" | "answer") {
                    let token = req["accessTicket"].as_str().unwrap();
                    assert!(headers.contains(&format!("X-VeloDesk-Access: {token}\r\n")));
                } else {
                    assert!(!headers.contains("X-VeloDesk-Access:"));
                    assert_eq!(req["device"], "123");
                }
                let reply = match expected {
                    "owner-connect" => serde_json::json!({"handle":"channel","accessTicket":"first"}),
                    "resume-connect" => {
                        assert_eq!(req["sessionId"], "session");
                        serde_json::json!({"accessTicket":"fresh"})
                    }
                    "offer" => serde_json::json!({"status":201,"body":"session"}),
                    _ => serde_json::json!({"status":204}),
                }.to_string();
                write!(stream, "HTTP/1.1 200 OK\r\nContent-Length: {}\r\n\r\n{reply}", reply.len()).unwrap();
            }
        });
        let info = bridge.owner_connect("123").unwrap();
        let mut req = serde_json::json!({"action":"offer","handle":info["handle"],"accessTicket":info["accessTicket"]});
        let offer = bridge.signal(&req).unwrap();
        req["action"] = "answer".into();
        bridge.signal(&req).unwrap();
        let renewed = bridge.signal(&serde_json::json!({
            "action":"resume-connect","handle":info["handle"],"device":info["ownerDevice"],"sessionId":offer["body"]
        })).unwrap();
        req["action"] = "offer".into();
        req["accessTicket"] = renewed["accessTicket"].clone();
        assert_eq!(req["accessTicket"], "fresh");
        bridge.signal(&req).unwrap();
        worker.join().unwrap();
    }

    #[test]
    fn admission_headers_are_scoped_and_cannot_inject_headers() {
        let mut v = serde_json::json!({"action":"offer","accessTicket":"test_ticket"});
        assert_eq!(session_headers(&v).unwrap(), "X-VeloDesk-Access: test_ticket\r\n");
        v["action"] = "answer".into();
        assert_eq!(session_headers(&v).unwrap(), "X-VeloDesk-Access: test_ticket\r\nPrefer: wait=5\r\n");
        v["action"] = "resume-connect".into();
        assert_eq!(session_headers(&v).unwrap(), "");
        v["action"] = "offer".into();
        v["accessTicket"] = "x\r\nExtra: forged".into();
        assert!(session_headers(&v).is_err());
        assert!(!crate::sessioninfo::reconnect_allowed(&parse_reply(b"HTTP/1.1 403 Forbidden\r\n\r\nUnauthorized").unwrap_err()));
    }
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
        assert_eq!(
            parse_reply(b"HTTP/1.1 200 OK\r\nContent-Length: 29\r\n\r\n{\"ok\":false,\"error\":\"denied\"}")
                .unwrap_err(),
            "denied"
        );
        assert_eq!(
            parse_reply(b"HTTP/1.1 403 Forbidden\r\nContent-Length: 2\r\n\r\n{}")
                .unwrap_err(),
            "会话请求被拒绝 (HTTP 403)"
        );
    }
}
