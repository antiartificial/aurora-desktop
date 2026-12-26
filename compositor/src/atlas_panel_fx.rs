//! Surface-owned, bounded Atlas panel effect protocol.
//!
//! Validates bounded presentation signals for an optional, per-window Atlas panel effect.

use std::time::Instant;

use smithay::{
    desktop::Window,
    reexports::wayland_server::{
        Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource,
        backend::{ClientId, GlobalId},
        protocol::wl_surface::WlSurface,
    },
    utils::{Physical, Rectangle},
    wayland::seat::WaylandFocus,
};

use crate::{Aurora, state::ClientState};

pub mod server {
    use wayland_server;
    use wayland_server::protocol::*;

    pub mod __interfaces {
        use wayland_server::protocol::__interfaces::*;
        wayland_scanner::generate_interfaces!("protocols/aurora-atlas-panel-v1.xml");
    }
    use self::__interfaces::*;
    wayland_scanner::generate_server_code!("protocols/aurora-atlas-panel-v1.xml");
}

pub use server::aurora_atlas_panel_manager_v1::AuroraAtlasPanelManagerV1;
pub use server::aurora_atlas_panel_v1::AuroraAtlasPanelV1;

#[derive(Clone, Debug)]
pub struct PanelEffectState {
    pub region: Rectangle<i32, Physical>,
    pub palette_seed: u32,
    pub image_count: u32,
    pub video_count: u32,
    pub document_count: u32,
    pub selected_count: u32,
    pub selected_center: Option<(u16, u16)>,
    pub last_frame_request: Instant,
}

#[derive(Debug)]
pub struct EffectData {
    surface: WlSurface,
}

pub type PolicyMessage = (u32, u32, u32, u32, u32);

fn policy_message(state: &Aurora) -> PolicyMessage {
    let policy = state.fx.atlas_panel_effect_policy();
    let theme = state.fx.theme.atlas_panel_fx;
    let motion = match state.fx.theme.motion.mode {
        crate::fx::theme::MotionMode::Off => 0,
        crate::fx::theme::MotionMode::Reduced => 1,
        crate::fx::theme::MotionMode::Full => 2,
    };
    (
        u32::from(policy.is_some()),
        if policy.is_some() {
            (theme.max_region_fraction * 1000.0).round() as u32
        } else {
            0
        },
        policy.map_or(0, |p| p.max_fps as u32),
        if policy.is_some() {
            (theme.strength * 1000.0).round() as u32
        } else {
            0
        },
        motion,
    )
}

/// Notify bound Atlas effect objects only when effective theme policy changes.
/// Called after theme polling and before drawing.
pub fn sync_policy(state: &mut Aurora) {
    let current = policy_message(state);
    for (resource, sent) in state.atlas_panel_effect_resources.values_mut() {
        if *sent == current {
            continue;
        }
        resource.policy(current.0, current.1, current.2, current.3, current.4);
        *sent = current;
    }
}

pub fn create_global(dh: &DisplayHandle) -> GlobalId {
    dh.create_global::<Aurora, AuroraAtlasPanelManagerV1, ()>(1, ())
}

impl GlobalDispatch<AuroraAtlasPanelManagerV1, ()> for Aurora {
    fn bind(
        _state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<AuroraAtlasPanelManagerV1>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        data_init.init(resource, ());
    }

    fn can_view(client: Client, _global_data: &()) -> bool {
        client
            .get_data::<ClientState>()
            .and_then(|data| data.domain.as_ref())
            .is_some_and(|domain| domain.name.starts_with("win-atlas-"))
    }
}

impl Dispatch<AuroraAtlasPanelManagerV1, ()> for Aurora {
    fn request(
        state: &mut Self,
        client: &Client,
        _resource: &AuroraAtlasPanelManagerV1,
        request: <AuroraAtlasPanelManagerV1 as Resource>::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        use server::aurora_atlas_panel_manager_v1::Request;
        match request {
            Request::GetEffect { id, surface } => {
                let owns_surface = surface
                    .client()
                    .is_some_and(|owner| owner.id() == client.id());
                let mapped_toplevel = state
                    .space
                    .elements()
                    .any(|window: &Window| window.wl_surface().as_deref() == Some(&surface));
                if !owns_surface || !mapped_toplevel {
                    surface.post_error(
                        server::aurora_atlas_panel_v1::Error::InvalidSurface,
                        "effect surface must be this client's mapped toplevel",
                    );
                    return;
                }
                if state.atlas_panel_effect_owners.contains(&surface.id()) {
                    surface.post_error(
                        server::aurora_atlas_panel_v1::Error::InvalidSurface,
                        "a surface may have only one effect object",
                    );
                    return;
                }
                let surface_id = surface.id();
                let effect = data_init.init(id, EffectData { surface });
                let message = policy_message(state);
                effect.policy(message.0, message.1, message.2, message.3, message.4);
                state
                    .atlas_panel_effect_resources
                    .insert(surface_id.clone(), (effect.clone(), message));
                state.atlas_panel_effect_owners.insert(surface_id);
            }
            Request::Destroy => {}
        }
    }
}

impl Dispatch<AuroraAtlasPanelV1, EffectData> for Aurora {
    fn request(
        state: &mut Self,
        client: &Client,
        resource: &AuroraAtlasPanelV1,
        request: <AuroraAtlasPanelV1 as Resource>::Request,
        data: &EffectData,
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        use server::aurora_atlas_panel_v1::Request;
        match request {
            Request::SetState {
                x,
                y,
                width,
                height,
                palette_seed,
                image_count,
                video_count,
                document_count,
                selected_x,
                selected_y,
                selected_count,
            } => {
                let same_owner = data
                    .surface
                    .client()
                    .is_some_and(|owner| owner.id() == client.id())
                    && resource
                        .client()
                        .is_some_and(|owner| owner.id() == client.id());
                let Some(window) = state
                    .space
                    .elements()
                    .find(|window: &&Window| window.wl_surface().as_deref() == Some(&data.surface))
                else {
                    state.atlas_panel_effects.remove(&data.surface.id());
                    state.atlas_panel_effect_owners.remove(&data.surface.id());
                    resource.post_error(
                        server::aurora_atlas_panel_v1::Error::InvalidSurface,
                        "effect owner is no longer a mapped toplevel",
                    );
                    return;
                };
                if !same_owner {
                    resource.post_error(
                        server::aurora_atlas_panel_v1::Error::InvalidSurface,
                        "effect object and surface must have the same client owner",
                    );
                    return;
                }
                if !state.atlas_panel_effect_owners.contains(&data.surface.id()) {
                    resource.post_error(
                        server::aurora_atlas_panel_v1::Error::InvalidSurface,
                        "effect object no longer owns a registered surface",
                    );
                    return;
                }
                if width == 0 || height == 0 || x < 0 || y < 0 {
                    resource.post_error(
                        server::aurora_atlas_panel_v1::Error::InvalidRegion,
                        "effect region must have a non-negative origin and non-empty size",
                    );
                    return;
                }

                let Some(policy) = state.fx.atlas_panel_effect_policy() else {
                    state.atlas_panel_effects.remove(&data.surface.id());
                    return;
                };
                let scale = state.output_scale();
                let owner_size = window.geometry().size;
                let owner = Rectangle::<i32, Physical>::from_size(
                    (
                        (owner_size.w as f64 * scale)
                            .round()
                            .clamp(1.0, i32::MAX as f64) as i32,
                        (owner_size.h as f64 * scale)
                            .round()
                            .clamp(1.0, i32::MAX as f64) as i32,
                    )
                        .into(),
                );
                let requested = Rectangle::<i32, Physical>::new(
                    (
                        (x as f64 * scale).round().clamp(0.0, i32::MAX as f64) as i32,
                        (y as f64 * scale).round().clamp(0.0, i32::MAX as f64) as i32,
                    )
                        .into(),
                    (
                        (width as f64 * scale).round().clamp(1.0, i32::MAX as f64) as i32,
                        (height as f64 * scale).round().clamp(1.0, i32::MAX as f64) as i32,
                    )
                        .into(),
                );
                let Some(region) = state.fx.atlas_panel_effect_region(owner, requested) else {
                    state.atlas_panel_effects.remove(&data.surface.id());
                    return;
                };
                // Policy is intentionally consulted per request, so a theme toggle takes effect
                // immediately even for an already-bound object. Off means the flat panel wins.
                // The client coordinates are normalized to its requested view rectangle. Rebase
                // them to the compositor-clamped region so the shader's focus remains attached to
                // the selected item even when a large view is reduced to the policy cap.
                let selection_point = |origin: i32,
                                       extent: u32,
                                       normalized: u32,
                                       bounded_origin: i32,
                                       bounded_extent: i32| {
                    let requested = (origin as f64 * scale).round()
                        + (extent as f64 * scale).round() * normalized.min(10_000) as f64
                            / 10_000.0;
                    (((requested - bounded_origin as f64) * 10_000.0 / bounded_extent.max(1) as f64)
                        .round() as i64)
                        .clamp(0, 10_000) as u16
                };
                let bounded_selection = (selected_count > 0).then_some((
                    selection_point(x, width, selected_x, region.loc.x, region.size.w),
                    selection_point(y, height, selected_y, region.loc.y, region.size.h),
                ));
                let now = Instant::now();
                let min_interval =
                    std::time::Duration::from_secs_f64(1.0 / policy.max_fps.max(1) as f64);
                let previous_frame = state
                    .atlas_panel_effects
                    .get(&data.surface.id())
                    .map(|old| old.last_frame_request);
                let should_redraw =
                    previous_frame.is_none_or(|last| now.duration_since(last) >= min_interval);
                let last_frame_request = if should_redraw {
                    now
                } else {
                    previous_frame.unwrap_or(now)
                };
                state.atlas_panel_effects.insert(
                    data.surface.id(),
                    PanelEffectState {
                        region,
                        palette_seed,
                        image_count: image_count.min(1_000_000),
                        video_count: video_count.min(1_000_000),
                        document_count: document_count.min(1_000_000),
                        selected_count: selected_count.min(1_000_000),
                        selected_center: bounded_selection,
                        last_frame_request,
                    },
                );
                if should_redraw {
                    state.request_winit_redraw();
                }
            }
            Request::Destroy => {}
        }
    }

    fn destroyed(
        state: &mut Self,
        _client: ClientId,
        _resource: &AuroraAtlasPanelV1,
        data: &EffectData,
    ) {
        state.atlas_panel_effects.remove(&data.surface.id());
        state.atlas_panel_effect_owners.remove(&data.surface.id());
        state
            .atlas_panel_effect_resources
            .remove(&data.surface.id());
        state.request_winit_redraw();
    }
}
