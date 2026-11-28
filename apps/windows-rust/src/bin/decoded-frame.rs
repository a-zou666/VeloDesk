#![windows_subsystem = "windows"]
use slint::winit_030::WinitWindowAccessor;
use slint::{ComponentHandle, Timer, TimerMode};
use std::{
    cell::RefCell,
    path::PathBuf,
    rc::Rc,
    time::{Duration, Instant},
};
slint::slint! {export component FrameWindow inherits Window {
    title: "Media Foundation H264 · 真实解码像素";
    background: #14283c; default-font-family: "Microsoft YaHei UI";
    in property <image> frame;
    Image { source: root.frame; width: 100%; height: 100%; image-fit: fill; }
}}
fn percentile(v: &[f64], p: f64) -> f64 {
    let mut a = v.to_vec();
    a.sort_by(f64::total_cmp);
    a[(p * a.len() as f64).ceil() as usize - 1]
}
fn run() -> Result<(), Box<dyn std::error::Error>> {
    let args: Vec<String> = std::env::args().collect();
    if args.len() != 3 {
        return Err("usage: decoded-frame input-prefix output-dir".into());
    }
    let prefix = &args[1];
    let out = PathBuf::from(&args[2]);
    let meta: serde_json::Value =
        serde_json::from_slice(&std::fs::read(format!("{prefix}.json"))?)?;
    let w = meta["width"].as_u64().ok_or("width")? as u32;
    let h = meta["height"].as_u64().ok_or("height")? as u32;
    let bytes = std::fs::read(format!("{prefix}.rgba"))?;
    if bytes.len() != w as usize * h as usize * 4 {
        return Err("RGBA size mismatch".into());
    }
    let instance = wgpu::Instance::new(wgpu::InstanceDescriptor {
        backends: wgpu::Backends::DX12,
        flags: Default::default(),
        memory_budget_thresholds: Default::default(),
        backend_options: Default::default(),
        display: None,
    });
    let adapter =
        pollster::block_on(instance.request_adapter(&wgpu::RequestAdapterOptions::default()))?;
    let info = adapter.get_info();
    if info.device_type == wgpu::DeviceType::Cpu {
        return Err("hardware GPU required".into());
    }
    let (device, queue) =
        pollster::block_on(adapter.request_device(&wgpu::DeviceDescriptor::default()))?;
    slint::BackendSelector::new()
        .backend_name("winit".into())
        .renderer_name("femtovg-wgpu".into())
        .require_wgpu_30(slint::wgpu_30::WGPUConfiguration::Manual {
            instance,
            adapter,
            device: device.clone(),
            queue: queue.clone(),
        })
        .select()?;
    let texture = device.create_texture(&wgpu::TextureDescriptor {
        label: Some("MF decoded pixels via measured CPU upload"),
        size: wgpu::Extent3d {
            width: w,
            height: h,
            depth_or_array_layers: 1,
        },
        mip_level_count: 1,
        sample_count: 1,
        dimension: wgpu::TextureDimension::D2,
        format: wgpu::TextureFormat::Rgba8Unorm,
        usage: wgpu::TextureUsages::COPY_DST
            | wgpu::TextureUsages::TEXTURE_BINDING
            | wgpu::TextureUsages::RENDER_ATTACHMENT,
        view_formats: &[],
    });
    let ui = FrameWindow::new()?;
    ui.set_frame(slint::Image::try_from(texture.clone())?);
    ui.show()?;
    ui.window().with_winit_window(|w| w.set_decorations(false));
    ui.window().set_size(slint::PhysicalSize::new(w, h));
    let samples = Rc::new(RefCell::new(Vec::<f64>::new()));
    let record = samples.clone();
    let weak = ui.as_weak();
    let timer = Timer::default();
    let mut count = 0;
    let error = Rc::new(RefCell::new(None));
    let e = error.clone();
    let out2 = out.clone();
    timer.start(TimerMode::Repeated,Duration::from_millis(17),move||{
        let u=weak.unwrap();
        if count==121 {
            let result=(||->Result<(),Box<dyn std::error::Error>>{let pixels=u.window().take_snapshot()?;if pixels.width()!=w||pixels.height()!=h{return Err("snapshot dimensions differ".into());}
                // Rendering may color-manage; preserve measured pixel difference, not an assumed identity.
                let max_error=pixels.as_bytes().iter().zip(&bytes).map(|(a,b)|a.abs_diff(*b)).max().ok_or("empty snapshot")?;
                let mut enc=png::Encoder::new(std::fs::File::create(out2.join("decoded-presented.png"))?,w,h);enc.set_color(png::ColorType::Rgba);enc.set_depth(png::BitDepth::Eight);enc.write_header()?.write_image_data(pixels.as_bytes())?;
                std::fs::write(out2.join("presentation.json"),serde_json::to_vec_pretty(&serde_json::json!({"adapter":info.name,"source":"Media Foundation decoded RGBA; CPU readback path","width":w,"height":h,"uploads":record.borrow().len(),"upload_gpu_complete_p50_ms":percentile(&record.borrow(),0.5),"upload_gpu_complete_p95_ms":percentile(&record.borrow(),0.95),"snapshot_max_channel_error":max_error,"upload_samples_ms":&*record.borrow()}))?)?;
                if max_error>2{return Err(format!("presentation pixel error {max_error} > 2").into());}Ok(())})();
            if let Err(err)=result{*e.borrow_mut()=Some(err.to_string());}slint::quit_event_loop().expect("end presentation");return;
        }
        let t=Instant::now();queue.write_texture(wgpu::TexelCopyTextureInfo{texture:&texture,mip_level:0,origin:wgpu::Origin3d::ZERO,aspect:wgpu::TextureAspect::All},&bytes,wgpu::TexelCopyBufferLayout{offset:0,bytes_per_row:Some(w*4),rows_per_image:Some(h)},wgpu::Extent3d{width:w,height:h,depth_or_array_layers:1});let submission=queue.submit([]);device.poll(wgpu::PollType::Wait{submission_index:Some(submission),timeout:None}).expect("GPU upload completion");if count>0{record.borrow_mut().push(t.elapsed().as_secs_f64()*1000.);}count+=1;u.window().request_redraw();
    });
    slint::run_event_loop()?;
    timer.stop();
    if let Some(e) = error.borrow_mut().take() {
        return Err(e.into());
    }
    Ok(())
}
fn main() {
    if let Err(e) = run() {
        std::fs::write(
            "output/h264-probe/presentation-error.json",
            serde_json::json!({"error":e.to_string()}).to_string(),
        )
        .expect("write error");
        std::process::exit(1);
    }
}
