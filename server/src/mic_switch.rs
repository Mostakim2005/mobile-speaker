use windows::core::{GUID, HRESULT, IUnknown, Interface, PCWSTR};
use windows::Win32::Devices::FunctionDiscovery::PKEY_Device_FriendlyName;
use windows::Win32::Media::Audio::{
    DEVICE_STATE_ACTIVE, IMMDeviceEnumerator, MMDeviceEnumerator, eCapture, eConsole,
};
use windows::Win32::System::Com::{
    CLSCTX_ALL, COINIT_MULTITHREADED, CoCreateInstance, CoInitializeEx, CoTaskMemFree, STGM_READ,
};

const CLSID_POLICY_CONFIG_CLIENT: GUID = GUID::from_u128(0x870af99c_171d_4f9e_af0d_e63df40c2bc9);
const IID_IPOLICY_CONFIG: GUID = GUID::from_u128(0xf8679f50_850a_41cf_9c72_430f290290c8);

#[repr(C)]
#[allow(non_snake_case)]
struct IPolicyConfigVtbl {
    base: windows::core::IUnknown_Vtbl,
    GetMixFormat: usize,
    GetDeviceFormat: usize,
    ResetDeviceFormat: usize,
    SetDeviceFormat: usize,
    GetProcessingPeriod: usize,
    SetProcessingPeriod: usize,
    GetShareMode: usize,
    SetShareMode: usize,
    GetPropertyValue: usize,
    SetPropertyValue: usize,
    SetDefaultEndpoint: unsafe extern "system" fn(
        this: *mut std::ffi::c_void,
        wszDeviceId: PCWSTR,
        eRole: u32,
    ) -> HRESULT,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct VirtualMicEndpoint {
    pub id: String,
    pub name: String,
}

/// Returns true if a Windows capture (recording) endpoint name belongs to a
/// supported virtual audio cable (VB-CABLE Output or OSS Virtual-Audio-Driver).
pub fn is_virtual_mic_capture_name(name: &str) -> bool {
    let lower = name.to_ascii_lowercase();
    if lower.contains("cable input") {
        return false;
    }
    lower.contains("cable output")
        || lower.contains("vb-audio virtual")
        || lower.contains("virtual audio driver")
        || (lower.contains("virtual") && lower.contains("microphone"))
}

fn ensure_com_initialized() {
    unsafe {
        let _ = CoInitializeEx(None, COINIT_MULTITHREADED);
    }
}

fn get_default_capture_device_id(enumerator: &IMMDeviceEnumerator) -> Option<String> {
    unsafe {
        let device = enumerator.GetDefaultAudioEndpoint(eCapture, eConsole).ok()?;
        let raw_id = device.GetId().ok()?;
        let id_str = raw_id.to_string().ok();
        CoTaskMemFree(Some(raw_id.0 as *const std::ffi::c_void));
        id_str
    }
}

/// Finds the first active Windows recording endpoint matching VB-CABLE Output
/// or Virtual-Audio-Driver.
pub fn find_virtual_mic_capture_endpoint() -> Option<VirtualMicEndpoint> {
    ensure_com_initialized();
    unsafe {
        let enumerator: IMMDeviceEnumerator =
            CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL).ok()?;
        let collection = enumerator
            .EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE)
            .ok()?;
        let count = collection.GetCount().ok()?;
        for idx in 0..count {
            let Ok(device) = collection.Item(idx) else { continue };
            let Ok(props) = device.OpenPropertyStore(STGM_READ) else { continue };
            let Ok(prop) = props.GetValue(&PKEY_Device_FriendlyName) else { continue };
            let friendly = prop.to_string();
            if is_virtual_mic_capture_name(&friendly) {
                if let Ok(raw_id) = device.GetId() {
                    let id = raw_id.to_string().ok();
                    CoTaskMemFree(Some(raw_id.0 as *const std::ffi::c_void));
                    if let Some(id) = id {
                        return Some(VirtualMicEndpoint { id, name: friendly });
                    }
                }
            }
        }
    }
    None
}

fn set_default_endpoint_all_roles(device_id: &str) -> Result<(), String> {
    ensure_com_initialized();
    let wide: Vec<u16> = device_id.encode_utf16().chain(std::iter::once(0)).collect();
    unsafe {
        let unk: IUnknown = CoCreateInstance(&CLSID_POLICY_CONFIG_CLIENT, None, CLSCTX_ALL)
            .map_err(|e| format!("CPolicyConfigClient unavailable: {}", e))?;
        let mut raw: *mut std::ffi::c_void = std::ptr::null_mut();
        unk.query(&IID_IPOLICY_CONFIG, &mut raw)
            .ok()
            .map_err(|e| format!("IPolicyConfig QueryInterface failed: {}", e))?;
        if raw.is_null() {
            return Err("IPolicyConfig pointer was null".to_string());
        }

        let vtbl = *(raw as *const *const IPolicyConfigVtbl);
        let pcwstr = PCWSTR(wide.as_ptr());
        let mut result = Ok(());
        // Apply to eConsole (0), eMultimedia (1), and eCommunications (2).
        for role in 0u32..3 {
            let hr = ((*vtbl).SetDefaultEndpoint)(raw, pcwstr, role);
            if hr.is_err() {
                result = Err(format!("SetDefaultEndpoint(role={}) failed: {}", role, hr));
                break;
            }
        }
        ((*vtbl).base.Release)(raw);
        result
    }
}

/// RAII guard that switches the Windows default recording device to the virtual
/// cable and guarantees restoration of the previous microphone on drop.
pub struct DefaultMicGuard {
    previous_id: Option<String>,
    switched_name: Option<String>,
    active: bool,
}

impl DefaultMicGuard {
    pub fn activate_virtual_mic() -> Result<Self, String> {
        ensure_com_initialized();
        let target = find_virtual_mic_capture_endpoint()
            .ok_or_else(|| "No virtual microphone capture endpoint found (install VB-CABLE)".to_string())?;

        let previous_id = unsafe {
            CoCreateInstance::<_, IMMDeviceEnumerator>(&MMDeviceEnumerator, None, CLSCTX_ALL)
                .ok()
                .and_then(|en| get_default_capture_device_id(&en))
        };

        // Already pointing at the virtual mic — nothing to switch or restore.
        if previous_id.as_deref() == Some(target.id.as_str()) {
            return Ok(Self {
                previous_id: None,
                switched_name: Some(target.name),
                active: false,
            });
        }

        set_default_endpoint_all_roles(&target.id)?;
        Ok(Self {
            previous_id,
            switched_name: Some(target.name),
            active: true,
        })
    }

    pub fn switched_device_name(&self) -> Option<&str> {
        self.switched_name.as_deref()
    }

    pub fn restore(&mut self) {
        if self.active {
            if let Some(ref prev) = self.previous_id {
                let _ = set_default_endpoint_all_roles(prev);
            }
            self.active = false;
        }
    }
}

impl Drop for DefaultMicGuard {
    fn drop(&mut self) {
        self.restore();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn recognizes_vb_cable_and_virtual_audio_driver_capture_names() {
        assert!(is_virtual_mic_capture_name("CABLE Output (VB-Audio Virtual Cable)"));
        assert!(is_virtual_mic_capture_name("Microphone (Virtual Audio Driver)"));
        assert!(is_virtual_mic_capture_name("Virtual Audio Driver"));
        assert!(!is_virtual_mic_capture_name("CABLE Input (VB-Audio Virtual Cable)"));
        assert!(!is_virtual_mic_capture_name("Microphone Array (Realtek Audio)"));
    }
}
