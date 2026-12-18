//! lnome: merges a surface's damage rectangles when that's cheaper than handling them apart.
//!
//! Every damage rectangle costs niri a fixed amount of work on top of its pixels: a texture
//! upload call for shm buffers, and a clipped draw of every element over it. Measured on NVIDIA
//! (2026-12-13, lnome-wallpaper text mode, ~100 rectangles a frame → 1): about 10 µs per
//! rectangle, the cost of uploading roughly 25,000 pixels. So two rectangles are merged when
//! their bounding box covers fewer than PENALTY pixels more than they do apart.

use smithay::utils::Rectangle;
use smithay::wayland::compositor::Damage;

/// Extra pixels a merge may add, for one rectangle less.
const PENALTY: i64 = 25_000;
/// Above this many rectangles, rows of them are first joined into bands (keeps it cheap).
const MAX_PAIRWISE: usize = 48;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct R {
    x0: i32,
    y0: i32,
    x1: i32,
    y1: i32,
}

impl R {
    fn area(&self) -> i64 {
        i64::from(self.x1 - self.x0) * i64::from(self.y1 - self.y0)
    }

    fn union(&self, o: &R) -> R {
        R {
            x0: self.x0.min(o.x0),
            y0: self.y0.min(o.y0),
            x1: self.x1.max(o.x1),
            y1: self.y1.max(o.y1),
        }
    }
}

/// Merges rectangles in place; returns how many there are now.
fn merge(rects: &mut Vec<R>) -> usize {
    rects.retain(|r| r.x1 > r.x0 && r.y1 > r.y0);
    if rects.len() < 2 {
        return rects.len();
    }

    // Many: join neighbours in reading order first, as long as each join stays worth it.
    if rects.len() > MAX_PAIRWISE {
        rects.sort_by_key(|r| (r.y0, r.x0));
        let mut out: Vec<R> = Vec::with_capacity(rects.len());
        for r in rects.drain(..) {
            let full = out.len() >= MAX_PAIRWISE;
            if let Some(last) = out.last_mut() {
                let u = last.union(&r);
                if u.area() - last.area() - r.area() < PENALTY || full {
                    *last = u;
                    continue;
                }
            }
            out.push(r);
        }
        *rects = out;
    }

    // Then the cheapest merge first, while one is worth doing.
    loop {
        let mut best: Option<(usize, usize, i64)> = None;
        for i in 0..rects.len() {
            for j in i + 1..rects.len() {
                let grow = rects[i].union(&rects[j]).area() - rects[i].area() - rects[j].area();
                if grow < PENALTY && best.is_none_or(|(_, _, g)| grow < g) {
                    best = Some((i, j, grow));
                }
            }
        }
        let Some((i, j, _)) = best else {
            break;
        };
        let u = rects[i].union(&rects[j]);
        rects[i] = u;
        rects.swap_remove(j);
    }
    rects.len()
}

/// Merges a commit's damage, surface and buffer rectangles separately. Returns (before, after).
pub fn merge_damage(damage: &mut Vec<Damage>) -> (usize, usize) {
    let before = damage.len();
    if before < 3 {
        return (before, before);
    }
    let mut surf = Vec::new();
    let mut buf = Vec::new();
    for d in damage.iter() {
        match d {
            Damage::Surface(r) => surf.push(R {
                x0: r.loc.x,
                y0: r.loc.y,
                x1: r.loc.x.saturating_add(r.size.w),
                y1: r.loc.y.saturating_add(r.size.h),
            }),
            Damage::Buffer(r) => buf.push(R {
                x0: r.loc.x,
                y0: r.loc.y,
                x1: r.loc.x.saturating_add(r.size.w),
                y1: r.loc.y.saturating_add(r.size.h),
            }),
        }
    }
    // Surface rectangles are in logical pixels: a scaled surface has more buffer pixels each,
    // but the penalty is a rough number anyway.
    merge(&mut surf);
    merge(&mut buf);
    damage.clear();
    damage.extend(surf.into_iter().map(|r| {
        Damage::Surface(Rectangle::new((r.x0, r.y0).into(), (r.x1 - r.x0, r.y1 - r.y0).into()))
    }));
    damage.extend(buf.into_iter().map(|r| {
        Damage::Buffer(Rectangle::new((r.x0, r.y0).into(), (r.x1 - r.x0, r.y1 - r.y0).into()))
    }));
    (before, damage.len())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn r(x: i32, y: i32, w: i32, h: i32) -> R {
        R {
            x0: x,
            y0: y,
            x1: x + w,
            y1: y + h,
        }
    }

    #[test]
    fn rows_become_one() {
        // 100 one-row strips of a 384-wide grid: one box.
        let mut v: Vec<R> = (0..100).map(|y| r(10 + y % 7, y, 300, 1)).collect();
        assert_eq!(merge(&mut v), 1);
        assert_eq!(v[0], R { x0: 10, y0: 0, x1: 316, y1: 100 });
    }

    #[test]
    fn far_apart_big_rects_stay() {
        // Two 300×300 boxes in opposite corners of a 1920×1080 screen.
        let mut v = vec![r(0, 0, 300, 300), r(1620, 780, 300, 300)];
        assert_eq!(merge(&mut v), 2);
    }

    #[test]
    fn small_near_rects_merge() {
        let mut v = vec![r(0, 0, 10, 10), r(20, 0, 10, 10), r(0, 20, 10, 10)];
        assert_eq!(merge(&mut v), 1);
    }

    #[test]
    fn empty_dropped() {
        let mut v = vec![r(0, 0, 0, 10), r(5, 5, 10, 10)];
        assert_eq!(merge(&mut v), 1);
    }
}
