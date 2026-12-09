//! lnome: a glow and a shadow under the pointer (`cursor { glow {..} shadow {..} }`, written by
//! lnome Settings → Cursor into settings.kdl).
//!
//! Both are plain textures made on the CPU once and cached: the glow per (colour, radius, strength,
//! scale), the shadow per cursor frame (the frame's own alpha, blurred and darkened). Drawing them
//! is two more quads per frame under the cursor.

use std::cell::RefCell;
use std::collections::HashMap;

use niri_config::{CursorGlow, CursorShadow};
use smithay::backend::allocator::Fourcc;
use smithay::backend::renderer::element::memory::MemoryRenderBuffer;
use smithay::input::pointer::CursorIcon;
use smithay::utils::Transform;
use xcursor::parser::Image;

#[derive(Default)]
pub struct CursorFx {
    glow: RefCell<Option<(GlowKey, MemoryRenderBuffer)>>,
    shadows: RefCell<HashMap<ShadowKey, (MemoryRenderBuffer, i32)>>,
}

type GlowKey = ([u32; 4], u32, u32, i32);
type ShadowKey = (CursorIcon, i32, usize, u32, u32);

impl CursorFx {
    pub fn clear(&mut self) {
        *self.glow.get_mut() = None;
        self.shadows.get_mut().clear();
    }

    /// The glow texture (buffer scale `scale`) and its radius in logical pixels.
    pub fn glow(&self, glow: &CursorGlow, scale: i32) -> (MemoryRenderBuffer, f64) {
        let color = glow
            .color
            .map(|c| c.to_array_unpremul())
            .unwrap_or([1., 1., 1., 1.]);
        let radius = glow.radius.0;
        let strength = glow.strength.0;
        let key: GlowKey = (
            color.map(f32::to_bits),
            radius.to_bits() as u32,
            strength.to_bits() as u32,
            scale,
        );
        let mut cache = self.glow.borrow_mut();
        if let Some((k, buf)) = cache.as_ref() {
            if *k == key {
                return (buf.clone(), radius);
            }
        }
        let size = ((radius * 2.) * scale as f64).ceil().max(2.) as usize;
        let c = size as f64 / 2.;
        let mut data = vec![0u8; size * size * 4];
        for y in 0..size {
            for x in 0..size {
                let d = (((x as f64 + 0.5 - c).powi(2) + (y as f64 + 0.5 - c).powi(2)).sqrt() / c).min(1.);
                // Bright in the middle, a long soft falloff, exactly 0 at the edge.
                let a = strength * (-3.2 * d * d).exp() * (1. - d).powf(1.5) * color[3] as f64;
                let i = (y * size + x) * 4;
                // Argb8888 = B, G, R, A in memory; premultiplied.
                data[i] = (color[2] as f64 * a * 255.).round() as u8;
                data[i + 1] = (color[1] as f64 * a * 255.).round() as u8;
                data[i + 2] = (color[0] as f64 * a * 255.).round() as u8;
                data[i + 3] = (a * 255.).round() as u8;
            }
        }
        let buf = MemoryRenderBuffer::from_slice(
            &data,
            Fourcc::Argb8888,
            (size as i32, size as i32),
            scale,
            Transform::Normal,
            None,
        );
        *cache = Some((key, buf.clone()));
        (buf, radius)
    }

    /// The shadow of a cursor frame (same buffer scale as the cursor) and how many physical
    /// pixels it extends past the frame on each side (the blur).
    pub fn shadow(
        &self,
        shadow: &CursorShadow,
        icon: CursorIcon,
        scale: i32,
        idx: usize,
        frame: &Image,
    ) -> (MemoryRenderBuffer, i32) {
        let key: ShadowKey = (
            icon,
            scale,
            idx,
            shadow.strength.0.to_bits() as u32,
            shadow.softness.0.to_bits() as u32,
        );
        if let Some((buf, pad)) = self.shadows.borrow().get(&key) {
            return (buf.clone(), *pad);
        }
        let (w, h) = (frame.width as usize, frame.height as usize);
        let blur = ((shadow.softness.0 * scale as f64) / 2.).round().max(0.) as usize;
        let pad = blur * 2;
        let (ow, oh) = (w + 2 * pad, h + 2 * pad);
        let mut alpha = vec![0f32; ow * oh];
        for y in 0..h {
            for x in 0..w {
                let a = frame.pixels_rgba.get((y * w + x) * 4 + 3).copied().unwrap_or(0);
                alpha[(y + pad) * ow + x + pad] = a as f32 / 255.;
            }
        }
        // Two box blurs ≈ a gaussian.
        for _ in 0..2 {
            box_blur(&mut alpha, ow, oh, blur);
        }
        let strength = shadow.strength.0 as f32;
        let mut data = vec![0u8; ow * oh * 4];
        for (i, a) in alpha.iter().enumerate() {
            data[i * 4 + 3] = (a * strength * 255.).round().clamp(0., 255.) as u8;
        }
        let buf = MemoryRenderBuffer::from_slice(
            &data,
            Fourcc::Argb8888,
            (ow as i32, oh as i32),
            scale,
            Transform::Normal,
            None,
        );
        let mut cache = self.shadows.borrow_mut();
        if cache.len() > 64 {
            cache.clear();
        }
        cache.insert(key, (buf.clone(), pad as i32));
        (buf, pad as i32)
    }
}

/// Horizontal then vertical box blur of radius `r`, in place.
fn box_blur(v: &mut [f32], w: usize, h: usize, r: usize) {
    if r == 0 {
        return;
    }
    let n = (2 * r + 1) as f32;
    let mut tmp = vec![0f32; v.len()];
    for y in 0..h {
        let row = &v[y * w..(y + 1) * w];
        for x in 0..w {
            let lo = x.saturating_sub(r);
            let hi = (x + r).min(w - 1);
            tmp[y * w + x] = row[lo..=hi].iter().sum::<f32>() / n;
        }
    }
    for x in 0..w {
        for y in 0..h {
            let lo = y.saturating_sub(r);
            let hi = (y + r).min(h - 1);
            let mut sum = 0.;
            for yy in lo..=hi {
                sum += tmp[yy * w + x];
            }
            v[y * w + x] = sum / n;
        }
    }
}
