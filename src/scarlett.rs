//! Identity checks used before delegating installed-title activation to the Xbox SDK.

use crate::development_layout::ScarlettApp;
use anyhow::{ensure, Context, Result};
use std::path::Path;
use windows_sys::Win32::{
    Foundation::ERROR_SUCCESS,
    Storage::Packaging::Appx::{
        FormatApplicationUserModelId, PackageFamilyNameFromFullName, PackageFamilyNameFromId,
        APPLICATION_USER_MODEL_ID_MAX_LENGTH, PACKAGE_FAMILY_NAME_MAX_LENGTH, PACKAGE_ID,
    },
};

pub struct TitleIdentity {
    family: String,
    version: String,
    aumid: String,
}

impl TitleIdentity {
    pub fn open(path: &str) -> Result<Self> {
        let image = crate::loader::load_executable(path)?;
        ensure!(
            crate::hle::is_game_os(&image),
            "Expected a Game OS image for Scarlett activation"
        );
        Self::from_manifest(ScarlettApp::open(Path::new(path))?)
    }

    pub fn version(&self) -> &str {
        &self.version
    }

    pub fn aumid(&self) -> &str {
        &self.aumid
    }

    pub fn verify_package(&self, full_name: &str) -> Result<()> {
        let parts: Vec<_> = full_name.split('_').collect();
        let [_, version, arch, resource, _] = parts.as_slice() else {
            anyhow::bail!("Expected a version-qualified installed package full name");
        };
        ensure!(
            *version == self.version,
            "The installed-package selection must match manifest version {}",
            self.version
        );
        ensure!(
            resource.is_empty()
                && ["neutral", "x64"]
                    .iter()
                    .any(|value| arch.eq_ignore_ascii_case(value)),
            "The installed-package selection must be a main Scarlett package"
        );

        let full = wide(full_name);
        let mut family = [0; PACKAGE_FAMILY_NAME_MAX_LENGTH as usize + 1];
        let mut length = family.len() as u32;
        let result = unsafe {
            PackageFamilyNameFromFullName(full.as_ptr(), &mut length, family.as_mut_ptr())
        };
        let installed_family = appmodel_string(result, &family, length)
            .context("Validating the selected package full name")?;
        ensure!(
            installed_family.eq_ignore_ascii_case(&self.family),
            "The installed-package selection must match the manifest name and publisher ({})",
            self.family
        );
        Ok(())
    }

    fn from_manifest(app: ScarlettApp) -> Result<Self> {
        let version = app
            .version
            .split('.')
            .map(str::parse::<u16>)
            .collect::<std::result::Result<Vec<_>, _>>()?;
        ensure!(version.len() == 4, "Expected a four-part package version");
        let version = version
            .iter()
            .map(u16::to_string)
            .collect::<Vec<_>>()
            .join(".");

        let mut name = wide(&app.name);
        let mut publisher = wide(&app.publisher);
        let id = PACKAGE_ID {
            name: name.as_mut_ptr(),
            publisher: publisher.as_mut_ptr(),
            ..Default::default()
        };
        let mut family = [0; PACKAGE_FAMILY_NAME_MAX_LENGTH as usize + 1];
        let mut family_length = family.len() as u32;
        let result =
            unsafe { PackageFamilyNameFromId(&id, &mut family_length, family.as_mut_ptr()) };
        let family_name = appmodel_string(result, &family, family_length)
            .context("Deriving the manifest package family")?;

        let entry = wide(&app.id);
        let mut aumid = [0; APPLICATION_USER_MODEL_ID_MAX_LENGTH as usize + 1];
        let mut aumid_length = aumid.len() as u32;
        let result = unsafe {
            FormatApplicationUserModelId(
                family.as_ptr(),
                entry.as_ptr(),
                &mut aumid_length,
                aumid.as_mut_ptr(),
            )
        };
        let aumid = appmodel_string(result, &aumid, aumid_length)
            .context("Deriving the manifest application ID")?;
        Ok(Self {
            family: family_name,
            version,
            aumid,
        })
    }
}

fn wide(value: &str) -> Vec<u16> {
    value.encode_utf16().chain([0]).collect()
}

fn appmodel_string(status: u32, buffer: &[u16], length: u32) -> Result<String> {
    if status != ERROR_SUCCESS {
        return Err(std::io::Error::from_raw_os_error(status as i32).into());
    }
    let length = length as usize;
    ensure!(
        length > 1 && length <= buffer.len() && buffer[length - 1] == 0,
        "Invalid Windows package identity result"
    );
    Ok(String::from_utf16(&buffer[..length - 1])?)
}
