use std::collections::HashSet;

#[derive(Default)]
pub struct Operations { keys: HashSet<String> }
impl Operations {
    pub fn start(&mut self,key:&str)->bool { self.keys.insert(key.to_owned()) }
    pub fn finish(&mut self,key:&str) { assert!(self.keys.remove(key),"completed unknown operation: {key}"); }
    pub fn any(&self)->bool { !self.keys.is_empty() }
    pub fn has(&self,key:&str)->bool { self.keys.contains(key) }
    pub fn group(&self,prefix:&str)->bool { self.keys.iter().any(|k|k==prefix||k.starts_with(&format!("{prefix}:"))) }
}
pub fn key(action:&str,target:&str)->String {
    match action {
        "login"|"register"|"logout"=>"account".into(),
        "share"|"stop"|"unattended-set"|"rotate-code"=>"share".into(),
        "saved"|"owner-connect"|"revoke"|"grant-revoke"|"forget"|"delete-device"|"rename-device"=>format!("{action}:{target}"),
        other=>other.to_owned(),
    }
}
#[derive(Default)]
pub struct Schedule { foreground:bool, status_at:u64, devices_at:u64 }
impl Schedule {
    pub fn poll(&mut self,now:u64,foreground:bool,sharing:bool,inflight:bool)->Option<bool> {
        if !foreground {self.foreground=false;return None;}
        if inflight {return None;}
        let resumed=!self.foreground;self.foreground=true;
        let full=resumed||now>=self.devices_at;
        if full||sharing&&now>=self.status_at {
            self.status_at=now+5000;if full { self.devices_at=now+30000; }
            Some(full)
        } else {None}
    }
}
#[cfg(test)]
pub fn changed_indices<T:PartialEq>(old:&[T],new:&[T])->Vec<usize> {
    new.iter().enumerate().filter(|(i,v)|old.get(*i)!=Some(*v)).map(|(i,_)|i).collect()
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test] fn polling_is_quiet_and_foreground_aware() {
        let mut schedule=Schedule::default();let busy=Operations::default();
        assert_eq!(schedule.poll(0,true,false,false),Some(true));
        assert_eq!(schedule.poll(5000,true,false,false),None);
        assert_eq!(schedule.poll(29999,true,false,false),None);
        assert_eq!(schedule.poll(30000,true,false,false),Some(true));assert!(!busy.any());
        assert_eq!(schedule.poll(35000,true,true,false),Some(false));
        assert_eq!(schedule.poll(40000,false,true,false),None);
        assert_eq!(schedule.poll(40001,true,true,false),Some(true));
        assert_eq!(schedule.poll(41000,false,false,false),None);
        assert_eq!(schedule.poll(41001,true,false,true),None);
        assert_eq!(schedule.poll(41002,true,false,false),Some(true));
    }
    #[test] fn same_values_do_not_update_rows() {
        assert!(changed_indices(&["a","b"],&["a","b"]).is_empty());
        assert_eq!(changed_indices(&["a","b"],&["a","c"]),vec![1]);
    }
    #[test] fn operation_busy_is_scoped_and_duplicates_are_blocked() {
        let mut busy=Operations::default();assert!(busy.start("account"));assert!(!busy.start("account"));
        assert!(!busy.has("share"));assert!(busy.start("saved:g1"));assert!(!busy.has("saved:g2"));
        busy.finish("account");assert!(busy.has("saved:g1"));busy.finish("saved:g1");assert!(!busy.any());
    }
}
