//! Optional NVML diagnostics for laptops. Mains online in sysfs does not
//! imply that NVIDIA has accepted the adapter at its full rating.
use std::ffi::{c_int, c_uint, c_void, CStr};

type Device = *mut c_void;

pub(super) fn read(index: u32) -> Option<u32> {
    // SAFETY: resolve the signatures from nvml.h before initializing NVML.
    // All calls and the matching shutdown finish before unloading the library.
    unsafe {
        let lib = libc::dlopen(c"libnvidia-ml.so.1".as_ptr(), libc::RTLD_NOW | libc::RTLD_LOCAL);
        if lib.is_null() {
            return None;
        }
        let symbol = |name: &CStr| {
            let ptr = libc::dlsym(lib, name.as_ptr());
            (!ptr.is_null()).then_some(ptr)
        };
        let result = (|| {
            let init: unsafe extern "C" fn() -> c_int =
                std::mem::transmute(symbol(c"nvmlInit_v2")?);
            let shutdown: unsafe extern "C" fn() -> c_int =
                std::mem::transmute(symbol(c"nvmlShutdown")?);
            let device: unsafe extern "C" fn(c_uint, *mut Device) -> c_int =
                std::mem::transmute(symbol(c"nvmlDeviceGetHandleByIndex_v2")?);
            let source: unsafe extern "C" fn(Device, *mut c_uint) -> c_int =
                std::mem::transmute(symbol(c"nvmlDeviceGetPowerSource")?);
            if init() != 0 {
                return None;
            }
            let mut gpu = std::ptr::null_mut();
            let mut value = 0;
            let ok = device(index, &mut gpu) == 0 && source(gpu, &mut value) == 0;
            shutdown();
            ok.then_some(value)
        })();
        libc::dlclose(lib);
        result
    }
}
