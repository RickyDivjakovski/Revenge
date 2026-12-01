//! Compatibility policy for the current native provider set.

use crate::loader::XboxExecutable;
use anyhow::{ensure, Result};

pub(crate) fn is_game_os(image: &XboxExecutable) -> bool {
    image.sections.iter().any(|section| section.name.eq_ignore_ascii_case(".xbld"))
}

/// Restrict process creation to the platform this provider can initialise.
/// The section marker and PE fields classify execution requirements. The Xbox platform owns title verification.
pub(crate) fn require_windows_provider(image: &XboxExecutable) -> Result<()> {
    ensure!(!is_game_os(image), "Xbox image requires a compatible Game OS runtime");
    ensure!(
        matches!(image.subsystem, 2 | 3) && image.entry_point != 0,
        "Native launch requires a Windows GUI or console executable with an entry point"
    );
    Ok(())
}
