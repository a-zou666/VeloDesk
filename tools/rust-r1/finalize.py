from pathlib import Path
import datetime
import hashlib
import json
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[2]
R1 = ROOT/'output/rust-r1'
H = ROOT/'output/h264-probe'
def read(p): return json.loads(p.read_text(encoding='utf-8-sig'))
def sha(p): return hashlib.sha256(p.read_bytes()).hexdigest()
now = datetime.datetime.now().astimezone().isoformat(timespec='seconds')
captures = []
for resolution in ['1280x720','1366x768','2560x1600']:
    w,h = map(int,resolution.split('x'))
    for scale in [100,150,200]:
        folder = R1/f'{resolution}-{scale}'
        report = read(folder/'report.json')
        assert report['error'] is None and len(report['captures']) == 4
        for c in report['captures']:
            assert (c['width'],c['height'],c['scale']) == (w,h,scale/100)
            assert Image.open(folder/c['file']).size == (w,h)
            captures.append(dict(c,path=str((folder/c['file']).relative_to(ROOT)),scale_source=report['scale_source']))
for name in ['native-dpi','logged-out-200']:
    folder=R1/name
    report=read(folder/'report.json')
    assert report['error'] is None
    captures.extend(dict(c,path=str((folder/c['file']).relative_to(ROOT)),scale_source=report['scale_source']) for c in report['captures'])
assert read(R1/'interaction/report.json')['passed']
assert read(R1/'single-instance.json')['FirstAliveAfterSecond']
(R1/'screenshot-index.json').write_text(json.dumps(captures,ensure_ascii=False,indent=2),encoding='utf-8')
sheet=Image.new('RGB',(1440,960),'white')
for row,resolution in enumerate(['1280x720','1366x768','2560x1600']):
    for col,scale in enumerate([100,150,200]):
        f=R1/f'{resolution}-{scale}'/'page-0.png'
        image=Image.open(f).convert('RGB');image.thumbnail((480,294))
        x,y=480*col,320*row
        ImageDraw.Draw(sheet).text((x+5,y+4),f'{resolution} / {scale}%',fill='black')
        sheet.paste(image,(x,y+22))
sheet.save(R1/'workbench-matrix.png')
licenses=R1/'licenses';licenses.mkdir(exist_ok=True)
license_source=ROOT/'apps/windows-rust/licenses/LicenseRef-Slint-Royalty-free-2.0.md'
(licenses/license_source.name).write_bytes(license_source.read_bytes())
(R1/'NOTICE').write_text('RDPPlus R1 native workbench preview. Slint 1.18.1 under Slint Royalty-free 2.0. The About page includes AboutSlint. This preview does not replace the installed client or include the R2 viewer. Full distribution license inventory remains an R3 packaging task.\n',encoding='utf-8')
(H/'WebRTC-NOTICE.txt').write_bytes((ROOT/'deps/webrtc/NOTICE').read_bytes())

d=read(H/'isolated/direct-metrics.json'); w=read(H/'isolated/webrtc-metrics.json'); px=read(H/'isolated/direct-pixels.json'); upload=read(H/'presentation.json'); wp=read(H/'webrtc-presentation/presentation.json')
assert d['frames']==w['frames']==px['decoded_frames']==180
assert d['d3d11_decoder_surface'] and w['d3d11_decoder_surface']
assert upload['snapshot_max_channel_error']==wp['snapshot_max_channel_error']==0
assert (H/'direct-decoded.rgba').read_bytes()==(H/'isolated/direct-decoded.rgba').read_bytes()
for folder in [R1,H]:
    names = [folder/'RDPPlus-R1.exe'] if folder==R1 else [folder/'probe-viewer-webrtc.exe']
    names += list(folder.glob('*.json'))
    values=[{'path':str(p.relative_to(ROOT)),'bytes':p.stat().st_size,'sha256':sha(p)} for p in names if p.name!='hashes.json']
    (folder/'hashes.json').write_text(json.dumps(values,ensure_ascii=False,indent=2),encoding='utf-8')

doc=ROOT/'docs/Rust前端方案.md'
text=doc.read_text(encoding='utf-8')
old='日期：2026-11-13。范围：框架探针、工程与接口设计；未进入 R1/R2/R3。'
text=text.replace(old,'日期：2026-11-13。最新进度：回执 #26 已授权并完成 R1 工作台与 viewer 专用 H264 最小探针；R2 全量集成待批准，R3 尚未进入。第 1–8 节保留 #25 阶段的历史测量与设计，第 9–10 节为当前结论。')
old='**结论：保留 Slint 默认选型，R0 暂不通过验收。** 两个原生 Demo 已编译运行并完成 GPU 截图和性能采样；真实中文 IME、托盘交互、开机启动及完整 DPI 工作区验证未完成。另外实测发现当前 libwebrtc 不含 H264 解码器，这是 viewer core 的集成障碍；按回执 #25 停止 Windows 后续实现，先交回执。'
text=text.replace(old,'**当前结论：采用 Slint；R1 已完成代码、截图和本地接口验收；H264 探针真实硬解与本机 WebRTC 像素验证通过。** 直接共享 MF NV12 解码面未通过，显式 CPU 读回→RGBA→wgpu/Slint 路径已测通。真实 IME、托盘点击及完整真实 DPI 矩阵保留为 R3 前人工必过项；不阻塞 R1。R2 全量集成仍等待监察批准。')
text+='''

## 9. 回执 #26：R1 工作台、托盘与设置

新增工程 `apps/windows-rust/`，工具 `tools/rust-r1/`；交付 `output/rust-r1/RDPPlus-R1.exe`。这是独立预览进程，不替换现有安装包。关闭窗口隐藏到自己的托盘；退出仅退出 R1 预览，不发送生产 `shutdown/window-closed`，现有 C# 托盘继续拥有生产生命周期。R3 才做接管。

- 四页：连接、远程协助、设备、设置；宽屏连接页右栏为常用设备；小高度切换紧凑密度，页面外壳不滚动。列表内部允许滚动。
- #25 规则：当前页不出现自指状态栏按钮；全局与卡片的 stop 都叫“停止远程协助”；常用/我的设备共用 ID→真实在线状态，查询缺失为“未获取”；徽标只计在线非本机；管理弹窗缺少授权时间时显示“未记录”；禁用按钮灰色并显示原因；截断文本悬停全文；倒计时两位分钟、末 60 秒警示色；管理授权与共享按钮同行；未实现入口隐藏。
- 连接提交属于 R2 viewer：本轮隐藏连接提交、owned/saved 会话按钮，不创建无法消费的 viewer handle，不用浏览器或假会话代替。连接字段与最近记录可填写。R1 不宣称远控会话已集成。
- 登录/注册/退出、画质与网络保存、授权读取/移除/撤销、共享启停/换码、二维码、复制诊断和日志目录使用现有本地 API。成功反馈定时消失，失败保留；密码提交后从 UI 清空。授权时间字段缺失不推算。换码只按显式操作依次 stop→share，失败直接显示，无自动重试。
- loopback HTTP 校验固定 127.0.0.1、有效端口及 43 字符 capability；不走代理、不跟随重定向；后台串行请求避免阻塞 UI；沿用 5 秒状态轮询。正常响应必需字段缺失报错，不把缺失 online 当作 true/false。
- 自定义按钮有键盘 Space/Return、焦点轮廓及 accessibility button 语义；真实 IME/键盘手感仍待人工验证。
- 关于页保留 AboutSlint；证据 `output/rust-r1/interaction/about-slint.png`，Slint 原文随预览保留。最终出货依赖许可清单在 R3 包装。

### 验证与证据

1. Release 构建成功；4 项单测通过：loopback/capability 边界、HTTP 重定向/截断/分块、真实在线状态合并、倒计时与缺失时间。日志 `tmp/r1-build.log`、`tmp/r1-tests.log`。
2. 独立 loopback 测试服务上的 13 步 UI/HTTP 交互通过，覆盖最近填入、未知在线、授权移除/撤销、保存失败回滚及成功保存、共享启停/换码、二维码解码、退出登录/登录、密码清空。只有夹具收到写操作。证据 `output/rust-r1/interaction/report.json`；夹具 QR 是解码测试图，不是假称可连接的真实二维码。
3. 生产 signal 只读调用 status/prefs/devices/grant-capabilities 成功，version=0.3.18-alpha、sharing=true、devices_count=2。证据 `output/rust-r1/live-readonly.json`，不包含账号、验证码或 capability。
4. 截图矩阵：1280×720 / 1366×768 / 2560×1600 × 100/150/200%，每组四页，共 36 张。另有实际 Windows 150% DPI 的四页与未登录 200% 四页，共 44 张页面图；使用合成状态并在界面标注。`screenshot-index.json` 记录物理尺寸与 scale 来源，`workbench-matrix.png` 汇总连接页。应用覆盖缩放不冒充系统 DPI；没有改变用户系统缩放。
5. R1 单实例：第二进程退出 0，第一进程存活，唤醒事件沿用同一实例；`single-instance.json`。此项不替代真实托盘点击验证。

复现：点源 `tools/overnight/rust-env.ps1`，进入 `apps/windows-rust` 后 `cargo build --offline --release --bin rdpplus-r1`、`cargo test --offline --release --bin rdpplus-r1`。根目录运行 `python tools/rust-r1/verify.py` 和 `tools/rust-r1/capture.ps1`。交互夹具强制服务版本为 R1-fixture；生产状态不能被测试入口写入。人工运行预览需显式传入 `--window-state <现有 window.json>`，不启动/接管现有 signal。

## 10. 回执 #26：Media Foundation H264 viewer 探针

源码 `.cache/h264-probe/mf_decoder.hpp`、`probe-viewer-webrtc.cpp`、`build.ps1`；程序 `output/h264-probe/probe-viewer-webrtc.exe`。只新增 viewer decoder/factory；编译时引用未修改的 NVENC、DesktopSource、HostSession 源码，运行独立进程中的合成 host，不抓桌面、不注入输入。既有 host/signal/托盘不停止或重启。内置 7 个 VP8/VP9/AV1 format 全部继续委托 builtin factory，合并后 8 个 format；没有 NullH264Decoder 路径。

### 解码与像素

- Microsoft H264 MFT + NVIDIA D3D11 device manager，要求 MF_SA_D3D11_AWARE；每个输出必须能取得 IMFDXGIBuffer、NV12、D3D11_BIND_DECODER，软件输出立即报错。GetDecoderInfo 只在收到实际硬解面后报告 hardware。
- RTP→MF sample timestamp 逐帧匹配；处理 MFT 输出类型变更及 display aperture。640×360 的 coded surface 实为 640×368；按合法 aperture 裁掉填充行，未用 clip 掩盖尺寸问题。
- 直接探针：现有 NVENC 编码 180 帧 1280×720 合成图，MF 解出 180 帧；每帧与对应源图做 I420 PSNR，最低 128 dB（libyuv 的相同像素上限），不是自然视频画质结论。
- 本机 WebRTC：原 host 合成 640×360 带边框图，协商 H264，180 帧校验左右边界亮度与 U/V，且加密数据通道 pong 通过。只发 ping，不发键鼠输入。原始 `webrtc-pixels.json` 与解码 RGBA 可复核。

### 延迟口径与实测

最终独立轮在本轮构建/截图结束后执行，未停止原生产程序。以下为 180 帧最近秩 p50/p95；包含冷首帧，不裁除离群值。解码计时从向 MFT 送帧前开始，到解码面后的 D3D11 event 完成；读回另计 CopySubresourceRegion/Map、分配 I420 与 NV12→I420。RGBA 转换独立计时；上传包含 queue.write_texture→GPU completion，不含窗口扫描输出。

| 路径 | p50 ms | p95 ms |
|---|---:|---:|
'''
text+=f'| 720p MFT→D3D11 完成 | {d["decode_p50_ms"]:.4f} | {d["decode_p95_ms"]:.4f} |\n'
text+=f'| 720p 读回 + NV12→I420 | {d["readback_i420_p50_ms"]:.4f} | {d["readback_i420_p95_ms"]:.4f} |\n'
text+=f'| 720p I420→RGBA | {px["i420_to_rgba_p50_ms"]:.4f} | {px["i420_to_rgba_p95_ms"]:.4f} |\n'
text+=f'| 720p RGBA→wgpu GPU 完成（120 次） | {upload["upload_gpu_complete_p50_ms"]:.4f} | {upload["upload_gpu_complete_p95_ms"]:.4f} |\n'
text+=f'| WebRTC 360p MFT→D3D11 完成 | {w["decode_p50_ms"]:.4f} | {w["decode_p95_ms"]:.4f} |\n'
text+=f'| WebRTC 360p 读回 + NV12→I420 | {w["readback_i420_p50_ms"]:.4f} | {w["readback_i420_p95_ms"]:.4f} |\n'
text+='''
并行构建轮曾有 WebRTC 解码 p95=18.6477 ms，保存在 `output/h264-probe/webrtc-metrics.json`；最终独立轮在 `output/h264-probe/isolated/`。两轮都完整保留，不宣称已定位波动根因，也不把独立轮当成持续负载下的保证。R2 集成评测应记录这项尾延迟。

### GPU 导入结论与显式 CPU 路径

MF 输出数组大小 6、BindFlags=512、MiscFlags=0；对实际解码面调用 IDXGIResource1::CreateSharedHandle 返回 E_INVALIDARG（0x80070057）。因此当前解码面不能直接跨 D3D11→D3D12/wgpu 共享。此结果不等于证明所有 GPU 中转转换路径不可行；GPU 中转资源复制/转换没有在本轮实现。

本轮按批准的非零拷贝分支，显式读回 I420→RGBA 后上传 wgpu，再由 Slint 导入同设备 RGBA texture。对直接解码的 720p 与 WebRTC 解码的 360p 均截图逐通道比对，最大差值均为 0；对应 `decoded-presented.png`、`presentation.json` 和 `webrtc-presentation/`。源直接帧与最终独立轮的 RGBA 逐字节相同。这个探针分阶段测量并呈现真实解码帧，没有宣称全速串联 viewer 已完成。

唯一推荐：R2 首版沿用已验证的 MF 硬解 + 显式 CPU 读回呈现路径，先把信令、输入、音频、剪贴板和端到端测量集成完成；本轮不提前实施 R2。需要监察批准 R2 全量集成。

复现：根目录 `.cache/h264-probe/build.ps1`；运行 `output/h264-probe/probe-viewer-webrtc.exe <新建的输出目录>`。点源 Rust 环境后在 `apps/windows-rust` 构建 `cargo build --offline --release --bin decoded-frame`，运行 `.cache/rust-target/release/decoded-frame.exe <解码 RGBA 文件前缀> <输出目录>`。原始日志 `tmp/h264-build.log`、`tmp/h264-isolated.log`，完整样本在 JSON 内。

### 待用户验证（R3 前必过）

- 中文 IME 真实组字、候选框位置与提交；不能用程序设字符串替代。
- 托盘图标可见性、左右键菜单、隐藏/恢复、主观操作手感。
- 实际系统 DPI 全矩阵、跨屏和工作区变化；当前只实测现有 150% 系统 DPI 一组。
- Android 手机/平板、横竖屏、三标签与会话工具栏真机截图。离线缓存没有 Robolectric/Paparazzi/android-all 渲染依赖；未额外安装或下载大依赖，未用旧版模拟器截图替代 0.3.24。

本轮没有公网部署、SSH、安装、commit/push、删除已有文件、修改 host 媒体/输入/连接逻辑或 Go API 语义。R2 待批，R3 待批及人工验证。
'''
doc.write_text(text,encoding='utf-8')
with (ROOT/'tmp/overnight-log.md').open('a',encoding='utf-8') as f:
    f.write(f'\n- {now}：#26 R1 里程碑完成。新增 apps/windows-rust 与 tools/rust-r1；release 构建、4 项单测、独立 loopback 的 13 步 UI/API 交互通过；生产 signal 仅 status/prefs/devices/grant-capabilities 只读通过。44 张页面截图（36 矩阵 + 4 实际 150% DPI + 4 未登录）及 AboutSlint；单实例第二进程退出 0、首进程存活。R2 会话动作隐藏。证据 output/rust-r1/，文档第 9 节。\n')
    f.write(f'\n- {now}：#26 H264 探针里程碑完成。180/180 720p 真实像素 PSNR min=128 dB；本机合成 host 的 H264 WebRTC 180 帧像素 + pong 通过；硬解面核验 NV12/BIND_DECODER。直接共享句柄 E_INVALIDARG，显式 CPU 读回/转换/upload 已测；720p/360p Slint 截图逐通道差 0。独立轮解码 p50/p95={d["decode_p50_ms"]:.4f}/{d["decode_p95_ms"]:.4f} ms，WebRTC={w["decode_p50_ms"]:.4f}/{w["decode_p95_ms"]:.4f} ms；先前 p95=18.6477 ms 波动原始数据保留，未声称根因已定位。文档第 10 节；到此交回执，R2 全量集成等待监察批准。\n')
print(json.dumps({'page_captures':len(captures),'about_capture':1,'r1_sha256':sha(R1/'RDPPlus-R1.exe'),'h264_sha256':sha(H/'probe-viewer-webrtc.exe'),'direct_decode_p50_p95':[d['decode_p50_ms'],d['decode_p95_ms']],'webrtc_decode_p50_p95':[w['decode_p50_ms'],w['decode_p95_ms']]},ensure_ascii=False))
