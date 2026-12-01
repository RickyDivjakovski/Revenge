//! Revenge - Xbox Series X|S Compatibility Layer
//!
//! Windows executable inspection, startup policy and development runtime providers.

#[cfg(all(windows, target_arch = "x86_64"))]
pub mod dependencies;
#[cfg(all(windows, target_arch = "x86_64"))]
mod development_layout;
#[cfg(all(windows, target_arch = "x86_64"))]
pub mod game_window;
#[cfg(all(windows, target_arch = "x86_64"))]
mod hle;
#[cfg(all(windows, target_arch = "x86_64"))]
pub mod kernel;
pub mod loader;
pub mod memory;
pub mod runtime;
#[cfg(all(windows, target_arch = "x86_64"))]
pub mod scarlett;
#[cfg(all(windows, target_arch = "x86_64"))]
pub mod storage;
#[cfg(all(windows, target_arch = "x86_64"))]
mod window_icon;
#[cfg(all(windows, target_arch = "x86_64"))]
mod windows_image;
