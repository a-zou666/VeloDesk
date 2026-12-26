use crate::bridge::Bridge;
use serde::{Deserialize, Serialize};
use std::{
    collections::VecDeque,
    path::Path,
    sync::{Arc, Condvar, Mutex},
    thread::{self, JoinHandle},
    time::{Duration, Instant},
};

const QUEUE_LIMIT: usize = 2048;

#[derive(Clone, Serialize, Deserialize)]
struct Event {
    seq: u64,
    at: String,
    line: String,
}
#[derive(Default)]
struct Pending {
    events: VecDeque<Event>,
    next: u64,
    urgent: bool,
    stopping: bool,
    dirty: bool,
}
struct Inbox {
    queue: Mutex<Pending>,
    wake: Condvar,
}
#[derive(Clone)]
pub struct Upload {
    inbox: Arc<Inbox>,
    owner: Arc<Mutex<Option<JoinHandle<()>>>>,
    samples_enabled: bool,
}
fn samples_opted_in(value: Option<&str>) -> bool {
    value.is_some_and(|v| v == "1" || v.eq_ignore_ascii_case("on") || v.eq_ignore_ascii_case("true"))
}

impl Upload {
    pub fn flush(&self) -> Result<(), String> {
        let deadline = Instant::now() + Duration::from_secs(8);
        let mut pending = self.inbox.queue.lock().expect("diagnostic queue mutex");
        pending.urgent = true;
        self.inbox.wake.notify_one();
        while !pending.events.is_empty() || pending.dirty {
            let now = Instant::now();
            if now >= deadline { return Err("等待诊断日志写入本地服务超时".into()); }
            pending = self.inbox.wake.wait_timeout(pending, deadline - now).expect("diagnostic flush wait").0;
        }
        Ok(())
    }
    pub fn start(bridge: Bridge, handle: String, session: String, scope: String) -> Result<Self, String> {
        let directory = bridge.source_directory.as_ref().ok_or("诊断日志缺少本地目录")?.join("diagnostic-pending");
        let mut pending=Pending::default();
        let context = if session.is_empty() && scope.is_empty() { None } else {
            if !safe_session(&session) || scope.len()!=64 || !scope.bytes().all(|c| c.is_ascii_hexdigit()) { return Err("诊断上下文无效".into()); }
            let file=directory.join(format!("{scope}-{session}.json"));
            if file.exists(){
                let spool=read_spool(&file)?;
                if spool.scope!=scope||spool.session!=session{return Err("诊断待传会话与文件名不一致".into());}
                pending.next=spool.next;pending.events=spool.events.into();pending.urgent=true;
            }
            Some((directory,session,scope))
        };
        let inbox = Arc::new(Inbox { queue: Mutex::new(pending), wake: Condvar::new() });
        let worker = inbox.clone();
        let owner = thread::Builder::new().name("viewer-diagnostics".into()).spawn(move || {
            let call = |session: &str, events: &[Event]| {
                bridge.call_until(
                    &serde_json::json!({"action":"viewer-diag","handle":handle,"session":session,"events":events}),
                    Instant::now() + Duration::from_secs(4),
                ).and_then(|reply| reply["queuedThrough"].as_u64().ok_or_else(|| "诊断日志未确认保存".into()))
            };
            if let Some((directory,session,scope)) = context {
                let file = directory.join(format!("{scope}-{session}.json"));
                run(worker, |events| call(&session,events), |events,next| save_spool(&file,&Spool{scope:scope.clone(),session:session.clone(),next,events:events.to_vec()}));
            } else { run(worker, |events| Ok(events.last().expect("diagnostic batch").seq), |_,_| Ok(())); }
        }).map_err(|e| format!("诊断上传线程创建失败：{e}"))?;
        let samples_enabled = samples_opted_in(std::env::var("RDPPLUS_DIAG_SAMPLES").ok().as_deref());
        Ok(Self { inbox, owner: Arc::new(Mutex::new(Some(owner))), samples_enabled })
    }
    pub fn record(&self, line: String, urgent: bool) {
        if !urgent && !self.samples_enabled {
            return;
        }
        let mut pending = self.inbox.queue.lock().expect("diagnostic queue mutex");
        if pending.stopping { return; }
        pending.next += 1;
        let seq = pending.next;
        let mut line = line;
        if pending.events.len() == QUEUE_LIMIT {
            pending.events.pop_front();
            line = "ANOMALY_DIAG_OVERFLOW dropped=1".into();
            eprintln!("VIEWER_DIAG memory_queue_full dropped=1");
        }
        pending.events.push_back(Event { seq, at: chrono::Utc::now().to_rfc3339_opts(chrono::SecondsFormat::Millis, true), line });
        pending.dirty = true;
        pending.urgent |= urgent;
        self.inbox.wake.notify_one();
    }
    // Called on the owner thread after the core has stopped. UI shutdown never waits here.
    pub fn finish(&self) {
        self.stop();
        if let Some(owner) = self.owner.lock().expect("diagnostic owner mutex").take() {
            if owner.join().is_err() { eprintln!("VIEWER_DIAG worker_panicked"); }
        }
    }
    fn stop(&self) {
        self.inbox.queue.lock().expect("diagnostic queue mutex").stopping = true;
        self.inbox.wake.notify_one();
    }
}
impl Drop for Upload {
    fn drop(&mut self) {
        if Arc::strong_count(&self.owner) == 1 { self.stop(); }
    }
}

#[derive(Serialize, Deserialize)]
struct Spool {
    scope: String,
    session: String,
    next: u64,
    events: Vec<Event>,
}
fn safe_session(value: &str) -> bool {
    value.len()==36 && value.bytes().enumerate().all(|(i,c)| if [8,13,18,23].contains(&i) { c==b'-' } else { c.is_ascii_hexdigit() })
}
fn read_spool(path: &Path) -> Result<Spool,String> {
    let metadata=std::fs::metadata(path).map_err(|e|e.to_string())?;
    if metadata.len()>2*1024*1024 { return Err("诊断待传文件超过上限".into()); }
    let data=std::fs::read(path).map_err(|e|e.to_string())?;
    let spool: Spool=serde_json::from_slice(&data).map_err(|e|e.to_string())?;
    if !safe_session(&spool.session)||spool.scope.len()!=64||!spool.scope.bytes().all(|c|c.is_ascii_hexdigit())||spool.events.len()>QUEUE_LIMIT {return Err("诊断待传文件无效".into());}
    let mut last=0;
    for event in &spool.events {
        if event.seq<=last||event.seq>spool.next||event.line.len()>400||event.line.contains(['\r','\n'])||chrono::DateTime::parse_from_rfc3339(&event.at).is_err(){return Err("诊断待传记录无效".into());}
        last=event.seq;
    }
    Ok(spool)
}
fn save_spool(path: &Path, spool: &Spool) -> Result<(),String> {
    let directory=path.parent().ok_or("诊断待传文件缺少目录")?;
    std::fs::create_dir_all(directory).map_err(|e|e.to_string())?;
    static SERIAL: std::sync::atomic::AtomicU64=std::sync::atomic::AtomicU64::new(0);
    let temporary=path.with_extension(format!("{}-{}.new",std::process::id(),SERIAL.fetch_add(1,std::sync::atomic::Ordering::Relaxed)));
    {
        use std::io::Write;
        let mut file=std::fs::OpenOptions::new().write(true).create_new(true).open(&temporary).map_err(|e|e.to_string())?;
        let result=serde_json::to_writer(&mut file,spool).map_err(|e|e.to_string()).and_then(|_|file.flush().and_then(|_|file.sync_all()).map_err(|e|e.to_string()));
        if let Err(error)=result{drop(file);let _=std::fs::remove_file(&temporary);return Err(error);}
    }
    use std::os::windows::ffi::OsStrExt;
    use windows::{core::PCWSTR,Win32::Storage::FileSystem::{MoveFileExW,MOVEFILE_REPLACE_EXISTING,MOVEFILE_WRITE_THROUGH}};
    let from:Vec<_>=temporary.as_os_str().encode_wide().chain(Some(0)).collect();
    let to:Vec<_>=path.as_os_str().encode_wide().chain(Some(0)).collect();
    if let Err(error)=unsafe{MoveFileExW(PCWSTR(from.as_ptr()),PCWSTR(to.as_ptr()),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)} {let _=std::fs::remove_file(&temporary);return Err(error.to_string());}
    // Each native viewer owns one file. The Go bridge imports inactive files and
    // applies the shared queue limit without racing another active viewer.
    Ok(())
}

fn run(inbox: Arc<Inbox>, mut store: impl FnMut(&[Event]) -> Result<u64, String>, mut checkpoint: impl FnMut(&[Event],u64) -> Result<(),String>) {
    let mut next_upload = Instant::now() + Duration::from_secs(5);
    let mut retry_at = Instant::now();
    let mut backoff = Duration::from_secs(1);
    loop {
        let mut pending = inbox.queue.lock().expect("diagnostic queue mutex");
        loop {
            if pending.dirty {
                let events: Vec<_> = pending.events.iter().cloned().collect();
                let next = pending.next;
                drop(pending);
                let result = checkpoint(&events,next);
                pending = inbox.queue.lock().expect("diagnostic queue mutex");
                match result {
                    Ok(()) if pending.next == next => pending.dirty=false,
                    Ok(()) => {},
                    Err(error) => eprintln!("VIEWER_DIAG spool_failed error={error}"),
                }
                inbox.wake.notify_all();
            }
            let now = Instant::now();
            if pending.stopping && pending.events.is_empty() { return; }
            if !pending.events.is_empty() && (pending.stopping || (now >= retry_at && (pending.urgent || now >= next_upload))) { break; }
            let until = if pending.events.is_empty() { Duration::from_secs(5) } else {
                let due = if pending.urgent { retry_at } else { retry_at.max(next_upload) };
                due.saturating_duration_since(now)
            };
            pending = inbox.wake.wait_timeout(pending, until).expect("diagnostic queue wait").0;
        }
        let events: Vec<_> = pending.events.iter().take(120).cloned().collect();
        pending.urgent = false;
        let stopping = pending.stopping;
        drop(pending);
        let through = store(&events).and_then(|through| {
            if through < events.last().expect("nonempty diagnostic batch").seq { Err("诊断日志保存确认不完整".into()) } else { Ok(through) }
        });
        let mut pending = inbox.queue.lock().expect("diagnostic queue mutex");
        match through {
            Ok(through) => {
                while pending.events.front().is_some_and(|event| event.seq <= through) { pending.events.pop_front(); }
                pending.dirty = true;
                backoff = Duration::from_secs(1);
                retry_at = Instant::now();
                next_upload = Instant::now() + if pending.events.is_empty() { Duration::from_secs(5) } else { Duration::ZERO };
            }
            Err(error) => {
                eprintln!("VIEWER_DIAG bridge_failed pending={} retry_ms={} error={error}", pending.events.len(), backoff.as_millis());
                if stopping {
                    let events: Vec<_> = pending.events.iter().cloned().collect();
                    let next = pending.next;
                    drop(pending);
                    if let Err(error) = checkpoint(&events,next) { eprintln!("VIEWER_DIAG final_spool_failed error={error}"); }
                    return;
                }
                retry_at = Instant::now() + backoff;
                backoff = (backoff * 2).min(Duration::from_secs(30));
            }
        }
        inbox.wake.notify_all();
    }
}

pub fn metric(value: f64) -> String {
    if value.is_finite() && value.abs() <= 1_000_000_000. { format!("{value:.1}") } else { "-".into() }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn routine_samples_require_explicit_opt_in() {
        for value in [None, Some(""), Some("0"), Some("off"), Some("invalid")] {
            assert!(!samples_opted_in(value));
        }
        assert!(samples_opted_in(Some("1")));
        assert!(samples_opted_in(Some("ON")));
    }
    #[test]
    fn final_flush_keeps_sequence_until_durable_acknowledgement() {
        let inbox = Arc::new(Inbox { queue: Mutex::new(Pending::default()), wake: Condvar::new() });
        { let mut p = inbox.queue.lock().unwrap(); p.stopping = true;
          p.events.push_back(Event { seq: 7, at: "2026-12-16T10:00:00Z".into(), line: "VIEWER_FAILED state=3".into() }); }
        let mut calls = 0;
        run(inbox.clone(), |batch| { calls += 1; assert_eq!(batch[0].seq, 7); Ok(7) }, |_,_|Ok(()));
        assert_eq!(calls, 1);
        assert!(inbox.queue.lock().unwrap().events.is_empty());
    }
    #[test]
    fn incomplete_ack_does_not_remove_pending_diagnostics() {
        let inbox = Arc::new(Inbox { queue: Mutex::new(Pending::default()), wake: Condvar::new() });
        { let mut p = inbox.queue.lock().unwrap(); p.stopping = true;
          p.events.push_back(Event { seq: 7, at: "2026-12-16T10:00:00Z".into(), line: "VIEWER_FAILED state=3".into() }); }
        run(inbox.clone(), |_| Ok(6), |_,_|Ok(()));
        assert_eq!(inbox.queue.lock().unwrap().events[0].seq, 7);
    }
    #[test]
    fn nonfinite_or_unbounded_metrics_cannot_poison_a_batch() {
        assert_eq!(metric(f64::NAN), "-"); assert_eq!(metric(f64::INFINITY), "-");
        assert_eq!(metric(1e100), "-"); assert_eq!(metric(12.34), "12.3");
    }
    #[test]
    fn disk_spool_survives_failed_upload_under_original_session() {
        let directory=std::env::temp_dir().join(format!("velodesk-diag-test-{}-{}",std::process::id(),chrono::Utc::now().timestamp_nanos_opt().unwrap()));
        let scope="a".repeat(64);let session="4b967fe0-157b-43cd-9cd8-fbd87ca161ee";
        let path=directory.join(format!("{scope}-{session}.json"));
        let inbox=Arc::new(Inbox{queue:Mutex::new(Pending::default()),wake:Condvar::new()});
        {let mut pending=inbox.queue.lock().unwrap();pending.next=7;pending.stopping=true;pending.dirty=true;pending.events.push_back(Event{seq:7,at:"2026-12-16T10:00:00Z".into(),line:"VIEWER_FAILED state=3".into()});}
        let concurrent=inbox.clone();let mut first=true;
        run(inbox, |_|Err("offline".into()), |events,next|{
            save_spool(&path,&Spool{scope:scope.clone(),session:session.into(),next,events:events.to_vec()})?;
            if first {
                first=false;let mut pending=concurrent.queue.lock().unwrap();pending.next=8;pending.dirty=true;
                pending.events.push_back(Event{seq:8,at:"2026-12-16T10:00:01Z".into(),line:"VIEWER_FAILED state=3".into()});
            }
            Ok(())
        });
        let restored=read_spool(&path).unwrap();
        assert_eq!(restored.events[0].seq,7);assert_eq!(restored.events[1].seq,8);assert_eq!(restored.next,8);assert_eq!(restored.session,session);
        std::fs::remove_file(path).unwrap();
        std::fs::remove_dir(directory).unwrap();
    }
    #[test]
    fn checkpoint_never_reads_or_removes_another_viewers_spool() {
        let directory=std::env::temp_dir().join(format!("velodesk-diag-isolation-{}-{}",std::process::id(),chrono::Utc::now().timestamp_nanos_opt().unwrap()));
        let scope="a".repeat(64);let current="4b967fe0-157b-43cd-9cd8-fbd87ca161ee";let other="5b967fe0-157b-43cd-9cd8-fbd87ca161ee";
        let make=|session:&str|Spool{scope:scope.clone(),session:session.into(),next:QUEUE_LIMIT as u64,events:(1..=QUEUE_LIMIT).map(|seq|Event{seq:seq as u64,at:"2026-12-16T10:00:00Z".into(),line:"VIEWER_FAILED state=3".into()}).collect()};
        let other_path=directory.join(format!("{scope}-{other}.json"));
        save_spool(&other_path,&make(other)).unwrap();
        let original=std::fs::read(&other_path).unwrap();
        let corrupt=directory.join("corrupt.json");std::fs::write(&corrupt,b"broken metadata").unwrap();
        let current_path=directory.join(format!("{scope}-{current}.json"));
        save_spool(&current_path,&make(current)).unwrap();
        assert_eq!(std::fs::read(&other_path).unwrap(),original);
        assert_eq!(std::fs::read(&corrupt).unwrap(),b"broken metadata");
        std::fs::remove_file(current_path).unwrap();std::fs::remove_file(other_path).unwrap();std::fs::remove_file(corrupt).unwrap();std::fs::remove_dir(directory).unwrap();
    }
    #[test]
    fn checkpoint_does_not_hold_producer_mutex_or_clear_new_events() {
        let inbox=Arc::new(Inbox{queue:Mutex::new(Pending::default()),wake:Condvar::new()});
        {let mut pending=inbox.queue.lock().unwrap();pending.next=1;pending.stopping=true;pending.dirty=true;pending.events.push_back(Event{seq:1,at:"2026-12-16T10:00:00Z".into(),line:"VIEWER_FAILED state=3".into()});}
        let observed=inbox.clone();let mut checkpoints=0;let mut submitted=Vec::new();
        run(inbox, |events|{submitted.extend(events.iter().map(|e|e.seq));Ok(events.last().unwrap().seq)}, |_,_|{
            let mut pending=observed.queue.try_lock().expect("disk checkpoint must not block producers");
            if checkpoints==0 {pending.next=2;pending.dirty=true;pending.events.push_back(Event{seq:2,at:"2026-12-16T10:00:01Z".into(),line:"VIEWER_FAILED state=3".into()});}
            checkpoints+=1;Ok(())
        });
        assert_eq!(submitted,vec![1,2]);assert!(checkpoints>=2);
    }
}
