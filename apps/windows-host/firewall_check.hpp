#pragma once
// Is there an enabled inbound "allow" rule for this executable in Windows Firewall? The
// installer adds one ("RDPPlus Host", apps/windows-host/installer.iss); the portable package
// cannot. Without it the firewall silently drops RDPT's direct UDP and only the relay works,
// so RDPT logs the answer (firewall=allowed|missing|off|unknown) next to its candidates.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <netfw.h>
#include <oleauto.h>
#include <string>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

inline std::string firewall_rule_state() {
  static const std::string cached = [] {
    wchar_t self[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, self, MAX_PATH)) return std::string("unknown");
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::string state = "unknown";
    INetFwPolicy2* policy = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, __uuidof(INetFwPolicy2), reinterpret_cast<void**>(&policy))) && policy) {
      long profiles = 0;
      policy->get_CurrentProfileTypes(&profiles);
      bool any_on = false;
      for (NET_FW_PROFILE_TYPE2 p : {NET_FW_PROFILE2_DOMAIN, NET_FW_PROFILE2_PRIVATE, NET_FW_PROFILE2_PUBLIC}) {
        VARIANT_BOOL on = VARIANT_FALSE;
        if ((profiles & p) && SUCCEEDED(policy->get_FirewallEnabled(p, &on)) && on) any_on = true;
      }
      if (!any_on) state = "off";
      else {
        state = "missing";
        INetFwRules* rules = nullptr;
        IUnknown* unknown = nullptr;
        IEnumVARIANT* it = nullptr;
        if (SUCCEEDED(policy->get_Rules(&rules)) && rules && SUCCEEDED(rules->get__NewEnum(&unknown)) && unknown &&
            SUCCEEDED(unknown->QueryInterface(__uuidof(IEnumVARIANT), reinterpret_cast<void**>(&it))) && it) {
          VARIANT v; VariantInit(&v);
          ULONG fetched = 0;
          while (state == "missing" && it->Next(1, &v, &fetched) == S_OK && fetched) {
            INetFwRule* rule = nullptr;
            if (v.vt == VT_DISPATCH && v.pdispVal && SUCCEEDED(v.pdispVal->QueryInterface(__uuidof(INetFwRule), reinterpret_cast<void**>(&rule))) && rule) {
              BSTR app = nullptr; VARIANT_BOOL enabled = VARIANT_FALSE;
              NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT; NET_FW_ACTION action = NET_FW_ACTION_BLOCK; long rule_profiles = 0;
              rule->get_Enabled(&enabled); rule->get_Direction(&dir); rule->get_Action(&action); rule->get_Profiles(&rule_profiles);
              if (enabled && dir == NET_FW_RULE_DIR_IN && action == NET_FW_ACTION_ALLOW && (rule_profiles & profiles) &&
                  SUCCEEDED(rule->get_ApplicationName(&app)) && app && _wcsicmp(app, self) == 0)
                state = "allowed";
              if (app) SysFreeString(app);
              rule->Release();
            }
            VariantClear(&v);
          }
        }
        if (it) it->Release();
        if (unknown) unknown->Release();
        if (rules) rules->Release();
      }
      policy->Release();
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return state;
  }();
  return cached;
}
