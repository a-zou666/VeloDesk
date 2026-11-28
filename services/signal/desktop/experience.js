"use strict";
const DeviceExperience = {
  clean: value => String(value).replace(/[^0-9]/g, "").slice(0, 9),
  format: value => String(value).replace(/[^0-9]/g, "").slice(0, 9).replace(/(.{3})(?=.)/g, "$1 "),
  expired: message => /授权已失效|授权已过期/.test(message),
  bounds: (width,height) => ({width:Math.floor(Math.min(1180,width*.9)),height:Math.floor(Math.min(860,height*.92))}),
};
function userError(error) {
  const message=String(error.message||error).replace(/\s*\(\d{3}\)\s*$/, "");
  if(/未知操作/.test(message))return "服务尚未升级。如需彻底取消，请在被控电脑的“管理授权”中撤销。";
  if(DeviceExperience.expired(message))return "授权已过期，请重新输入验证码连接";
  if(/Failed to fetch|NetworkError|fetch failed|timeout|dial tcp|connection refused|无法连接设备服务/i.test(message))return "无法连接服务器，请检查网络后重试";
  if(/ICE|HTTP|序号|远端显示信息/.test(message))return "未能连接电脑，请检查双方网络并使用电脑端最新验证码重试";
  return message;
}
function deviceIcon() {
  const box=node("span",null,"icon"),svg=document.createElementNS("http://www.w3.org/2000/svg","svg"),path=document.createElementNS(svg.namespaceURI,"path");
  svg.setAttribute("viewBox","0 0 24 24");svg.setAttribute("aria-hidden","true");path.setAttribute("d","M3 4h18v13H3ZM8 21h8M12 17v4");svg.append(path);box.append(svg);return box;
}
function explainSharingLogin() {
  modal("开启远程协助",[node("p","跨网络共享需要登录账号；同一 Wi-Fi 下可勾选“仅局域网”，无需登录。"),
    button("登录",()=>{$("dialog").close();$("account").click();},"primary"),
    button("改用局域网",()=>{$("dialog").close();$("lan").checked=true;$("share").click();})],null);
}
let windowChecked=false;
function updateSharingExperience(previousCode) {
  document.documentElement.dataset.desktop=String(!!state.tray);
  $("toggleCode").hidden=!state.sharing || !state.info?.code;
  if(!windowChecked && state.tray) {
    windowChecked=true;
    const screen=window.screen, bounds=DeviceExperience.bounds(screen.availWidth,screen.availHeight);
    // The launcher supplies first-run bounds. Preserve a valid restored window;
    // screen changes or an oversized restored window need correction.
    if(outerWidth>screen.availWidth || outerHeight>screen.availHeight || screenX<screen.availLeft || screenY<screen.availTop || screenX+outerWidth>screen.availLeft+screen.availWidth || screenY+outerHeight>screen.availTop+screen.availHeight) {
      window.resizeTo(bounds.width,bounds.height);
      window.moveTo(screen.availLeft+Math.round((screen.availWidth-bounds.width)/2),screen.availTop+Math.round((screen.availHeight-bounds.height)/2));
    }
  }
  if(previousCode && state.info?.code && previousCode!==state.info.code)$("codeUpdated").hidden=false;
  if(!state.sharing)$("codeUpdated").hidden=true;
  $("expiry").classList.toggle("urgent",!!state.info?.expires && state.info.expires-Date.now()/1000<=60);
  $("rotateCode").hidden=!state.sharing||!state.info?.code;
}
function grantDescription(g) {
  const kind={android:"Android",windows:"Windows",browser:"浏览器"}[g.kind]||"设备类型未记录";
  const last=g.lastConnected ? new Date(g.lastConnected*1000).toLocaleString("zh-CN") : "未记录";
  const days=Math.max(0,Math.ceil((g.expires-Date.now()/1000)/86400));
  return `${kind} · 上次连接：${last} · ${days ? "剩余 "+days+" 天" : "已过期"}`;
}
function expiredGrant(dev) {
  $("device").value=DeviceExperience.format(dev.id);$("code").value="";showPage("connect",true);
  modal("授权已过期",[node("p","授权已过期，请重新输入验证码连接。设备码已填好。是否从常用设备列表移除这条过期记录？")],async()=>{await api("forget",{grant:dev.grant});await refresh();},"从列表移除");
}
async function savedActions(dev) {
  const body=[node("p","从列表移除只删除本机记录；撤销授权会立即使服务端授权失效，并停止当前共享连接。")];
  let supported=false;
  try {supported=(await api("grant-capabilities")).holderRevoke===true;}
  catch(e) {if(!/未知操作/.test(e.message))throw e;}
  body.push(button("从列表移除",async()=>{await api("forget",{grant:dev.grant});$("dialog").close();await refresh();}));
  if(supported)body.push(button("撤销授权",async()=>{
    if(!confirm("撤销这台设备的授权？当前共享连接会停止。"))return;
    await api("grant-revoke",{grant:dev.grant});$("dialog").close();notice("授权已撤销");await refresh();
  },"small revoke"));
  else body.push(node("p","如需彻底取消，请在被控电脑的“管理授权”中撤销。","subtle"));
  modal(dev.name,body,null);
}
async function loadQualityCatalog() {
  const response=await fetch("/quality-tiers.json");if(!response.ok)throw Error("画质设置加载失败，请重新打开窗口");
  const catalog=await response.json();
  for(const id of ["quality","sessionQuality"]) {
    $(id).replaceChildren(...catalog.tiers.map(tier=>{const option=node("option",tier.label);option.value=tier.value;return option;}));
    $(id).value=catalog.default;
  }
  return catalog;
}
// Installed after app.js has supplied the shared modal/API helpers.
window.addEventListener("DOMContentLoaded",()=>{
  $("device").addEventListener("input",()=>{
    const value=$("device"),digits=DeviceExperience.clean(value.value.slice(0,value.selectionStart)).length;
    value.value=DeviceExperience.format(value.value);
    let cursor=0,count=0;while(cursor<value.value.length && count<digits)if(/[0-9]/.test(value.value[cursor++]))count++;
    value.setSelectionRange(cursor,cursor);
  });
  $("adminHelp").onclick=()=>modal("管理员窗口",[node("p","开启后可操作以管理员身份运行的应用。Windows 会在这台电脑弹出确认，需要本机用户同意；请只向信任的人共享。")],null);
  $("rotateCode").onclick=attempt(async()=>{
    if(!confirm("换一个验证码会停止当前共享连接，并重新开启远程协助。继续？"))return;
    const lan=$("lan").checked,admin=$("adminControl").checked;
    await api("stop");await api("share",{lan,admin});await refresh();$("codeUpdated").hidden=false;
  });
});
