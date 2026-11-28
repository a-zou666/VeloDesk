use crate::{Workbench,Result,save_png};
use slint::{ComponentHandle,Model};
use std::{path::PathBuf,time::{Duration,Instant},sync::atomic::Ordering};
use serde_json::json;

pub struct Checks {
    pub output:Option<PathBuf>,pub grants:Option<usize>,pub step:u32,pub started:Instant,
    pub last_capture:Instant,pub pixels:Option<Vec<u8>>,pub samples:Vec<(u128,usize,bool)>,
    pub model_mutations:usize,pub original_scroll:f32,
}
impl Checks {
    pub fn new(output:Option<PathBuf>,grants:Option<usize>)->Self {Self{output,grants,step:0,started:Instant::now(),last_capture:Instant::now(),pixels:None,samples:vec![],model_mutations:0,original_scroll:0.}}
    pub fn tick(&mut self,u:&Workbench,isolated:bool)->Result<bool> {
        let Some(path)=&self.output else{return Ok(false)};
        if !isolated { if !u.get_ready()&&self.started.elapsed()<Duration::from_secs(12){return Ok(false)}return Err("#28 checks require isolated R1-fixture bridge".into())}
        if self.step==0 && u.get_ready()&&!u.get_busy()&&self.started.elapsed()>Duration::from_secs(2) {
            std::fs::create_dir_all(path).map_err(|e|e.to_string())?;
            if let Some(count)=self.grants {
                u.set_page(1);
                if u.get_grants().row_count()!=count{return Err(format!("trusted count {} expected {count}",u.get_grants().row_count()))}
            }else{
                u.set_page(0);u.set_device_input("123 456 789".into());u.set_code_input("135790".into());u.set_options_open(true);
                u.set_saved_scroll(-100.);self.original_scroll=u.get_saved_scroll();
                u.invoke_command("refresh".into(),"".into());
                if !u.get_refresh_busy()||u.get_account_busy()||u.get_share_busy()||u.get_connect_busy(){return Err("refresh busy leaked into unrelated controls".into())}
            }
            self.step=1;self.started=Instant::now();return Ok(false)
        }
        if self.step==1 && !u.get_busy() && self.started.elapsed()>Duration::from_millis(800) {
            save_png(&path.join("before.png"),u.window().take_snapshot().map_err(|e|e.to_string())?)?;
            crate::native::whole_window(u,&path.join("whole-before.png"))?;
            if let Some(count)=self.grants {
                if count>0 {
                    let g=u.get_grants().row_data(0).expect("grant row");
                    u.invoke_command("confirm-revoke".into(),g.grant.clone());
                    if u.get_modal()!="confirm"{return Err("revoke has no confirmation".into())}
                    u.set_modal("".into()); // Cancel first; the fixture asserts no revoke was sent.
                    u.invoke_command(if count>1{"confirm-revoke-all"}else{"confirm-revoke"}.into(),if count>1{"".into()}else{g.grant});
                    u.invoke_command("confirmed".into(),"".into());self.step=3;return Ok(false)
                }
                self.write(u)?;return Ok(true)
            }
            self.original_scroll=u.get_saved_scroll();self.model_mutations=crate::MODEL_MUTATIONS.load(Ordering::Relaxed);self.started=Instant::now();self.step=2;
        }
        if self.step==2 {
            if u.get_busy(){return Err("background refresh changed busy".into())}
            if u.get_device_input()!="123 456 789"||u.get_code_input()!="135790"||!u.get_options_open()||u.get_saved_scroll()!=self.original_scroll{return Err("refresh changed input, expansion or scroll".into())}
            if self.last_capture.elapsed()>=Duration::from_millis(250) {
                let snapshot=u.window().take_snapshot().map_err(|e|e.to_string())?;
                let bytes=snapshot.as_bytes();let changed=self.pixels.as_ref().map(|before|before.chunks_exact(4).zip(bytes.chunks_exact(4)).filter(|(a,b)|a!=b).count()).unwrap_or(0);
                if changed>0 {save_png(&path.join(format!("changed-{}.png",self.started.elapsed().as_millis())),snapshot.clone())?;}
                self.samples.push((self.started.elapsed().as_millis(),changed,u.get_busy()));self.pixels=Some(bytes.to_vec());self.last_capture=Instant::now();
            }
            if self.started.elapsed()>=Duration::from_secs(30) {
                if crate::MODEL_MUTATIONS.load(Ordering::Relaxed)!=self.model_mutations{return Err("identical background data mutated the list model".into())}
                save_png(&path.join("after.png"),u.window().take_snapshot().map_err(|e|e.to_string())?)?;
                self.write(u)?;return Ok(true)
            }
        }
        if self.step==3&&!u.get_busy() {
            if u.get_grants().row_count()!=0{return Err("revoke did not remove trusted devices".into())}
            save_png(&path.join("after.png"),u.window().take_snapshot().map_err(|e|e.to_string())?)?;
            self.write(u)?;return Ok(true)
        }
        if self.started.elapsed()>Duration::from_secs(40){return Err("#28 UI check timed out".into())}Ok(false)
    }
    fn write(&self,u:&Workbench)->Result<()> {
        let path=self.output.as_ref().expect("output");
        let csv="elapsed_ms,changed_pixels,busy\n".to_owned()+&self.samples.iter().map(|(ms,n,b)|format!("{ms},{n},{b}\n")).collect::<String>();
        std::fs::write(path.join("pixel-differences.csv"),csv).map_err(|e|e.to_string())?;
        let report=json!({"passed":true,"expected_initial_grants":self.grants,"remaining_grants":u.get_grants().row_count(),"duration_ms":self.started.elapsed().as_millis(),"pixel_samples":self.samples.len(),"max_changed_pixels":self.samples.iter().map(|r|r.1).max().unwrap_or(0),"busy":u.get_busy(),"list_model_mutations":crate::MODEL_MUTATIONS.load(Ordering::Relaxed)-self.model_mutations,"input_preserved":u.get_device_input()=="123 456 789","code_preserved":u.get_code_input()=="135790","scroll_preserved":u.get_saved_scroll()==self.original_scroll,"options_preserved":u.get_options_open(),"synthetic_only":true});
        std::fs::write(path.join("report.json"),serde_json::to_vec_pretty(&report).map_err(|e|e.to_string())?).map_err(|e|e.to_string())
    }
}
