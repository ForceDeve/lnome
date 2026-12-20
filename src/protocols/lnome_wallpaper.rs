//! lnome_wallpaper_v1: lets lnome-wallpaper hand the compositor small buffers to scale with
//! sharp pixels, or a text-mode cell grid that the GPU expands into characters (see
//! resources/lnome-wallpaper-v1.xml and render_helpers/scaled_surface.rs).

use smithay::reexports::wayland_server::{
    Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource,
};
use smithay::wayland::compositor::{with_states, Cacheable};

use super::raw::lnome_wallpaper::v1::server::lnome_wallpaper_v1::{self, LnomeWallpaperV1};

const VERSION: u32 = 5;

/// How a surface's buffer is scaled; double-buffered surface state.
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub enum WallpaperScaling {
    #[default]
    Smooth,
    Sharp,
    TextCells,
    Generated,
}

impl Cacheable for WallpaperScaling {
    fn commit(&mut self, _dh: &DisplayHandle) -> Self {
        *self
    }

    fn merge_into(self, into: &mut Self, _dh: &DisplayHandle) {
        *into = self;
    }
}

/// The scaling in effect for `surface` (Smooth unless lnome-wallpaper asked otherwise).
/// lnome: the packaged scene program 100 draws (set_scene).
#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct WallpaperScene(pub Option<String>);

impl Cacheable for WallpaperScene {
    fn commit(&mut self, _dh: &DisplayHandle) -> Self {
        self.clone()
    }

    fn merge_into(self, into: &mut Self, _dh: &DisplayHandle) {
        *into = self;
    }
}

pub fn surface_scene(
    surface: &smithay::reexports::wayland_server::protocol::wl_surface::WlSurface,
) -> Option<String> {
    with_states(surface, |states| {
        states
            .cached_state
            .get::<WallpaperScene>()
            .current()
            .0
            .clone()
    })
}

pub fn surface_scaling(
    surface: &smithay::reexports::wayland_server::protocol::wl_surface::WlSurface,
) -> WallpaperScaling {
    with_states(surface, |states| {
        *states.cached_state.get::<WallpaperScaling>().current()
    })
}

pub struct LnomeWallpaperState {}

impl LnomeWallpaperState {
    pub fn new<D>(display: &DisplayHandle) -> Self
    where
        D: GlobalDispatch<LnomeWallpaperV1, ()>,
        D: Dispatch<LnomeWallpaperV1, ()>,
        D: 'static,
    {
        display.create_global::<D, LnomeWallpaperV1, _>(VERSION, ());
        Self {}
    }
}

impl<D> GlobalDispatch<LnomeWallpaperV1, (), D> for LnomeWallpaperState
where
    D: GlobalDispatch<LnomeWallpaperV1, ()>,
    D: Dispatch<LnomeWallpaperV1, ()>,
    D: 'static,
{
    fn bind(
        _state: &mut D,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<LnomeWallpaperV1>,
        _global_data: &(),
        data_init: &mut DataInit<'_, D>,
    ) {
        data_init.init(resource, ());
    }
}

impl<D> Dispatch<LnomeWallpaperV1, (), D> for LnomeWallpaperState
where
    D: Dispatch<LnomeWallpaperV1, ()>,
    D: 'static,
{
    fn request(
        _state: &mut D,
        _client: &Client,
        _resource: &LnomeWallpaperV1,
        request: <LnomeWallpaperV1 as Resource>::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, D>,
    ) {
        match request {
            lnome_wallpaper_v1::Request::Destroy => (),
            lnome_wallpaper_v1::Request::SetScaling { surface, scaling } => {
                let scaling = match scaling.into_result() {
                    Ok(lnome_wallpaper_v1::Scaling::Sharp) => WallpaperScaling::Sharp,
                    Ok(lnome_wallpaper_v1::Scaling::TextCells) => WallpaperScaling::TextCells,
                    Ok(lnome_wallpaper_v1::Scaling::Generated) => WallpaperScaling::Generated,
                    _ => WallpaperScaling::Smooth,
                };
                with_states(&surface, |states| {
                    *states.cached_state.get::<WallpaperScaling>().pending() = scaling;
                });
            }
            lnome_wallpaper_v1::Request::SetScene { surface, id } => {
                with_states(&surface, |states| {
                    *states.cached_state.get::<WallpaperScene>().pending() =
                        WallpaperScene(Some(id));
                });
            }
        }
    }
}

#[macro_export]
macro_rules! delegate_lnome_wallpaper {
    ($(@<$( $lt:tt $( : $clt:tt $(+ $dlt:tt )* )? ),+>)? $ty: ty) => {
        smithay::reexports::wayland_server::delegate_global_dispatch!($(@< $( $lt $( : $clt $(+ $dlt )* )? ),+ >)? $ty: [
            $crate::protocols::raw::lnome_wallpaper::v1::server::lnome_wallpaper_v1::LnomeWallpaperV1: ()
        ] => $crate::protocols::lnome_wallpaper::LnomeWallpaperState);

        smithay::reexports::wayland_server::delegate_dispatch!($(@< $( $lt $( : $clt $(+ $dlt )* )? ),+ >)? $ty: [
            $crate::protocols::raw::lnome_wallpaper::v1::server::lnome_wallpaper_v1::LnomeWallpaperV1: ()
        ] => $crate::protocols::lnome_wallpaper::LnomeWallpaperState);
    };
}
