use spacetimedb::{reducer, table, ReducerContext, Table};

#[table(accessor = ball, public)]
pub struct Ball {
    #[primary_key]
    #[auto_inc]
    pub id: u64,
    pub x: f32,
    pub y: f32,
    pub vx: f32,
    pub vy: f32,
    pub r: f32,
    pub color: u32,
}

#[reducer(init)]
pub fn init(_ctx: &ReducerContext) {}

#[reducer]
pub fn clear_balls(ctx: &ReducerContext) {
    let ids: Vec<u64> = ctx.db.ball().iter().map(|b| b.id).collect();
    for id in ids {
        ctx.db.ball().id().delete(id);
    }
}

#[reducer]
pub fn spawn_balls(ctx: &ReducerContext, count: u32) -> Result<(), String> {
    if count == 0 || count > 512 {
        return Err("count must be between 1 and 512".to_string());
    }

    let mut state: u32 = 0x1234_5678;
    let next_rand = |s: &mut u32| -> f32 {
        *s = s.wrapping_mul(1664525).wrapping_add(1013904223);
        ((*s >> 8) & 0xFFFF) as f32 / 65535.0
    };

    for _ in 0..count {
        let x = 50.0 + next_rand(&mut state) * 700.0;
        let y = 50.0 + next_rand(&mut state) * 500.0;
        let vx = (next_rand(&mut state) - 0.5) * 200.0;
        let vy = (next_rand(&mut state) - 0.5) * 200.0;
        let r = 8.0 + next_rand(&mut state) * 8.0;
        let color = 0xFF00_0000 | (state & 0x00FF_FFFF);
        ctx.db.ball().insert(Ball {
            id: 0,
            x,
            y,
            vx,
            vy,
            r,
            color,
        });
    }
    Ok(())
}

#[reducer]
pub fn tick_physics(
    ctx: &ReducerContext,
    dt: f32,
    width: f32,
    height: f32,
) -> Result<(), String> {
    let mut balls: Vec<Ball> = ctx.db.ball().iter().collect();
    balls.sort_unstable_by_key(|b| b.id);

    for b in &mut balls {
        b.x += b.vx * dt;
        b.y += b.vy * dt;

        if b.x - b.r < 0.0 {
            b.x = b.r;
            b.vx = -b.vx;
        } else if b.x + b.r > width {
            b.x = width - b.r;
            b.vx = -b.vx;
        }

        if b.y - b.r < 0.0 {
            b.y = b.r;
            b.vy = -b.vy;
        } else if b.y + b.r > height {
            b.y = height - b.r;
            b.vy = -b.vy;
        }
    }

    // Pairwise elastic collision
    let n = balls.len();
    for i in 0..n {
        for j in (i + 1)..n {
            let dx = balls[i].x - balls[j].x;
            let dy = balls[i].y - balls[j].y;
            let rsum = balls[i].r + balls[j].r;
            if dx * dx + dy * dy < rsum * rsum {
                let tvx = balls[i].vx;
                let tvy = balls[i].vy;
                balls[i].vx = balls[j].vx;
                balls[i].vy = balls[j].vy;
                balls[j].vx = tvx;
                balls[j].vy = tvy;
            }
        }
    }

    for b in balls {
        ctx.db.ball().id().update(b);
    }
    Ok(())
}
