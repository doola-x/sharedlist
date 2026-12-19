// the ascii mascot: a little guy with headphones and a scarf.
//   home / welcome / sign-in: hops between the boxes there, and now and then takes off and flies
//                             a lap with the background particles
//   sharedlist:               sits on the player controls above the volume slider (on phones, which
//                             have no slider, on the title bar) and bops along while music plays.
//                             turning the volume up knocks him off; he flies back
//   anywhere else:            flies off, and comes back when there's somewhere to be
//
// he's a rig, not a text block: every glyph is a sprite drawn at sub-pixel positions, posed by
// springs, so nothing snaps to a character grid. hops are ballistic arcs, flights join up with
// matching position and velocity, and the scarf is a small rope simulation.
(function () {
	const REDUCED = window.matchMedia('(prefers-reduced-motion: reduce)').matches;
	const PACE = 0.6;            // his clock against real time: scales every move, nod and blink
	const GRAVITY = 1500;        // px/s^2
	const CRUISE = 300;          // px/s in flight
	const PERCHES = '#services_connect, #services_connect button, #services_linked, '
		+ '.welcome-panel, .login-signup button, .signup input, .signup button';
	const TEXT = '#greeting, #services_connect, #services_linked, #home_hint, .welcome-panel, .login-signup, .signup';
	const DARK = { ink: '#000', halo: '#fdf5dd' };  // on the page
	const LIGHT = { ink: '#fff', halo: '#000' };    // over the black title bar

	const canvas = document.createElement('canvas');
	canvas.setAttribute('aria-hidden', 'true');
	// same layer as the nav but later in the document: over the nav, under modals and menus
	canvas.style.cssText = 'position:fixed;inset:0;width:100%;height:100%;z-index:9;pointer-events:none;';
	document.body.appendChild(canvas);
	const ctx = canvas.getContext('2d');
	let w = 0, h = 0, dpr = 1;
	function resize() {
		dpr = window.devicePixelRatio || 1;
		w = window.innerWidth;
		h = window.innerHeight;
		canvas.width = w * dpr;
		canvas.height = h * dpr;
	}

	const rand = (a, b) => a + Math.random() * (b - a);
	const clamp = (x, a, b) => Math.max(a, Math.min(b, x));
	const mix = (a, b, t) => a + (b - a) * t;
	const smooth = (a, b, x) => { const t = clamp((x - a) / (b - a), 0, 1); return t * t * (3 - 2 * t); };

	// --- glyph sprites: drawn once, large, then placed with drawImage. fillText can round glyphs
	// to whole pixels, which is exactly the jitter we don't want ---
	const FONT = 13, RES = 6, PAD = 5;
	const sprites = {};
	function sprite(ch) {
		if (sprites[ch]) return sprites[ch];
		const font = `bold ${FONT * RES}px Menlo, Consolas, "DejaVu Sans Mono", monospace`;
		const probe = document.createElement('canvas').getContext('2d');
		probe.font = font;
		const m = probe.measureText(ch);
		const gw = m.actualBoundingBoxLeft + m.actualBoundingBoxRight;
		const gh = m.actualBoundingBoxAscent + m.actualBoundingBoxDescent;
		const layer = (color, halo) => {
			const c = document.createElement('canvas');
			c.width = Math.ceil(gw + PAD * 2 * RES);
			c.height = Math.ceil(gh + PAD * 2 * RES);
			const g = c.getContext('2d');
			g.font = font;
			g.lineJoin = 'round';
			g.fillStyle = g.strokeStyle = color;
			// centred on the ink itself, so a glyph rotates and stretches about its middle
			const x = (c.width - gw) / 2 + m.actualBoundingBoxLeft;
			const y = (c.height - gh) / 2 + m.actualBoundingBoxAscent;
			if (halo) { g.lineWidth = 5 * RES; g.strokeText(ch, x, y); }
			g.fillText(ch, x, y);
			return c;
		};
		return sprites[ch] = {
			w: gw / RES + PAD * 2, h: gh / RES + PAD * 2, inkH: gh / RES,
			dark: { ink: layer(DARK.ink), halo: layer(DARK.halo, true) },
			light: { ink: layer(LIGHT.ink), halo: layer(LIGHT.halo, true) },
		};
	}

	// --- springs ---
	const springs = [];
	function spring(x, freq, damping) { // freq in Hz; damping 1 = no overshoot
		const s = { x, v: 0, t: x, k: (2 * Math.PI * freq) ** 2, c: 2 * damping * 2 * Math.PI * freq };
		springs.push(s);
		return s;
	}
	const pose = {
		crouch: spring(0, 3.2, 0.42), // 1 = knees bent, negative = stretched
		tilt: spring(0, 2.6, 0.8),
		fly: spring(0, 1.8, 1),
		sit: spring(0, 2.2, 1),
		lookX: spring(0, 1.6, 0.9),
		lookY: spring(0, 1.6, 0.9),
		nod: spring(0, 2.6, 0.5),     // head lags the body
		armL: spring(0.35, 2.6, 0.55),
		armR: spring(0.35, 2.6, 0.55),
		tuck: spring(0, 3, 0.7),      // knees up in the air
		kick: spring(0, 2.4, 0.5),    // feet trail sideways movement
		scale: spring(1, 1.6, 1),
		groove: spring(0, 0.8, 1),    // how much he's feeling the music
		bpm: spring(104, 0.5, 1),
	};

	// --- where he is ---
	const pos = { x: -90, y: 300 }, vel = { x: 0, y: 0 };
	let state = 'away';   // away | rest | windup | hop | glide | fly | fall
	let t = 0;            // seconds in this state
	let wait = 0;         // how long to rest
	let hopsLeft = 3;     // until the next flight
	let spot = null;      // what he's standing on (or heading for)
	let move = null;      // the current hop or glide
	let flight = null;
	let clock = 0, beat = 0;
	let eyes = 'o', nextBlink = 2, blink = -1;
	const mouse = { x: 0, y: 0, seen: -99 };
	const puffs = [];
	const enter = s => { state = s; t = 0; };

	const visible = el => { const r = el.getBoundingClientRect(); return r.width > 0 && r.height > 0; };
	const nav = document.querySelector('.topnav');

	// a spot remembers its element, so he moves with it when the layout does
	function spotPoint(s) {
		if (s.el.isConnected && visible(s.el)) {
			const r = s.el.getBoundingClientRect();
			if (s.sit) {
				const volume = s.el !== nav && document.getElementById('volume');
				if (volume) { const v = volume.getBoundingClientRect(); s.x = v.left + v.width / 2; s.y = r.top + 1; }
				else { s.x = r.right - 23; s.y = r.bottom - 1; }
			} else {
				s.x = r.left + s.f * r.width; s.y = r.top;
			}
		}
		return s;
	}
	const seat = () => {
		const volume = document.getElementById('volume');
		return volume && visible(volume) ? document.getElementById('controller') : nav;
	};
	const seatSpot = () => spotPoint({ el: seat(), sit: true });
	const seated = () => !!(spot && spot.sit && spot.el === seat());

	function textRects() {
		const out = [];
		document.querySelectorAll(TEXT).forEach(root => {
			const walk = document.createTreeWalker(root, NodeFilter.SHOW_TEXT);
			while (walk.nextNode()) {
				if (!walk.currentNode.data.trim()) continue;
				const range = document.createRange();
				range.selectNodeContents(walk.currentNode);
				out.push(...range.getClientRects());
			}
		});
		return out;
	}

	// somewhere new to stand: on top of a box, not over anyone's text, preferably not far
	function pickSpot() {
		const els = [...document.querySelectorAll(PERCHES)].filter(visible);
		if (!els.length) return null;
		const text = textRects();
		let best = null, bestScore = Infinity;
		for (let i = 0; i < 40; i++) {
			const el = els[Math.floor(Math.random() * els.length)];
			const r = el.getBoundingClientRect();
			const inset = Math.min(16, r.width / 2);
			const x = rand(r.left + inset, r.right - inset);
			if (x < 30 || x > w - 30 || r.top < 20 || r.top > h) continue;
			const dist = Math.hypot(x - pos.x, r.top - pos.y);
			const covers = text.some(b => b.right > x - 24 && b.left < x + 24 && b.bottom > r.top - 48 && b.top < r.top - 1);
			const score = (covers ? 2000 : 0) + (dist < 50 ? 1000 : 0) + Math.abs(dist - 170) + rand(0, 220);
			if (score < bestScore) { bestScore = score; best = { el, f: (x - r.left) / r.width }; }
		}
		return best && spotPoint(best);
	}

	// what this page wants of him. pages swap their markup while loading, so "nothing here" has
	// to last a moment before he leaves
	let mode = 'none', emptySince = 0, nextLook = 0;
	function checkPage() {
		if (clock < nextLook) return;
		nextLook = clock + 0.15;
		let now = 'none';
		if (document.getElementById('art')) now = 'sit';
		else if ([...document.querySelectorAll(PERCHES)].some(visible)) now = 'roam';
		if (now !== 'none') { mode = now; emptySince = clock; }
		else if (clock - emptySince > 0.6) mode = 'none';
	}

	// --- moves ---
	function startGlide(to) { // a curve that keeps his current velocity and ends settling downward
		const d = Math.hypot(to.x - pos.x, to.y - pos.y);
		spot = to;
		move = { x: pos.x, y: pos.y, vx: vel.x, vy: vel.y, time: clamp(d / 330, 0.85, 1.9) };
		enter('glide');
	}
	function startHop() {
		const d = Math.abs(spot.x - pos.x);
		const apex = Math.min(pos.y, spot.y) - rand(30, 46) - d * 0.1;
		const up = Math.sqrt(2 * (pos.y - apex) / GRAVITY), down = Math.sqrt(2 * (spot.y - apex) / GRAVITY);
		move = { x: pos.x, y: pos.y, vx: (spot.x - pos.x) / (up + down), vy: -GRAVITY * up, time: up + down, tx: spot.x, ty: spot.y };
		pose.crouch.t = -0.25;
		enter('hop');
	}
	function startFlight() {
		vel.x = 150; vel.y = -clamp(120 + pos.y, 200, 400); // less of a leap near the top of the screen
		flight = { heading: Math.atan2(vel.y, vel.x), speed: Math.hypot(vel.x, vel.y), turn: 0, stage: 'climb', since: 0 };
		puff(8);
		enter('fly');
	}
	function comeIn() { // from beyond the left edge, the way the particles do
		pos.x = -90; pos.y = rand(h * 0.35, h * 0.75);
		flight = { heading: -0.2, speed: CRUISE, turn: 0, stage: 'arrive', since: 0 };
		vel.x = Math.cos(-0.2) * CRUISE; vel.y = Math.sin(-0.2) * CRUISE;
		pose.tilt.x = pose.tilt.t = tiltFor(-0.2); pose.tilt.v = 0;
		pose.fly.x = 1;
		pose.sit.x = pose.sit.v = 0;
		enter('fly');
		resetScarf();
	}
	function land(speed) {
		pose.crouch.v += clamp(speed / 45, 2, 15);
		pose.nod.v += clamp(speed / 40, 2, 12);
		if (!spot.sit) puff(Math.round(clamp(speed / 110, 2, 6)));
		pos.x = spot.x; pos.y = spot.y; vel.x = vel.y = 0;
		wait = rand(0.9, 2.4);
		enter('rest');
	}
	function fallOff() { // slips off his seat: tips over sideways and drops off the screen
		const side = Math.random() < 0.5 ? -1 : 1;
		vel.x = side * rand(25, 45); vel.y = 0;
		move = { spin: side * rand(2.4, 3.4) };
		spot = null;
		enter('fall');
	}
	const tiltFor = heading => heading + Math.PI / 2 - 0.3;

	function puff(n) {
		for (let i = 0; i < n; i++) {
			const side = i % 2 ? 1 : -1;
			puffs.push({ x: pos.x + side * rand(2, 8), y: pos.y - 2, vx: side * rand(15, 70), vy: -rand(5, 45), age: 0, life: rand(0.35, 0.7), ch: '.' });
		}
	}

	function fly(dt) {
		const f = flight;
		f.since += dt;
		// level off around the middle of the screen, where the particles are, then drift up like they do
		const level = f.stage === 'climb' ? clamp((h * 0.42 - pos.y) / 220, -0.6, 0.75) : pos.y < 130 ? 0.1 : -0.2;
		let turn = clamp((level + Math.sin(clock * 2.1) * 0.14 - f.heading) * 3.5, -3.6, 3.6);
		if (f.stage === 'climb' && f.since > 1.3) {
			f.stage = 'loop'; f.since = 0;
			f.dir = pos.y < h * 0.45 ? 1 : -1; // loop whichever way there's room
			f.from = f.heading;
		}
		if (f.stage === 'loop') {
			turn = 5.2 * f.dir;
			if ((f.heading - f.from) * f.dir > 2 * Math.PI - 0.5) {
				// a full turn looks the same as none: unwind it, so he doesn't spin back later
				f.heading -= 2 * Math.PI * f.dir;
				pose.tilt.x -= 2 * Math.PI * f.dir;
				f.stage = 'cruise'; f.since = 0;
			}
		}
		f.turn += (turn - f.turn) * (1 - Math.exp(-7 * dt));
		f.speed += (CRUISE - f.speed) * (1 - Math.exp(-2 * dt));
		f.heading += f.turn * dt;
		vel.x = Math.cos(f.heading) * f.speed; vel.y = Math.sin(f.heading) * f.speed;
		pos.x += vel.x * dt; pos.y += vel.y * dt;
		pose.tilt.t = tiltFor(f.heading);

		f.trail = (f.trail || 0) + dt;
		if (f.trail > 0.07) {
			f.trail = 0;
			puffs.push({ x: pos.x - vel.x * 0.07, y: pos.y - 20 - vel.y * 0.07 + rand(-7, 7), vx: vel.x * 0.25, vy: vel.y * 0.25, age: 0, life: rand(0.5, 0.9), ch: '*.+'[Math.floor(rand(0, 3))] });
		}

		if (f.stage === 'arrive') {
			if (mode === 'none') f.stage = 'cruise';
			else if (f.since > 0.45) { const to = mode === 'sit' ? seatSpot() : pickSpot(); if (to) startGlide(to); }
		} else if (mode === 'sit') {
			if (f.stage !== 'loop') startGlide(seatSpot());
		} else if (pos.x > w + 90 || pos.y < -90 || pos.y > h + 120) {
			enter('away');
			wait = rand(0.2, 0.7);
		}
	}

	function act(dt) {
		t += dt;
		if (state === 'away') {
			if (mode !== 'none' && t > wait) comeIn();
			return;
		}
		if (spot && state !== 'fly') spotPoint(spot);

		if (state === 'rest' || state === 'windup') {
			// layout jumps (content loading in above him) are eased into, not teleported
			const k = Math.abs(spot.x - pos.x) + Math.abs(spot.y - pos.y) > 4 ? 1 - Math.exp(-11 * dt) : 1 - Math.exp(-40 * dt);
			pos.x += (spot.x - pos.x) * k; pos.y += (spot.y - pos.y) * k;
			vel.x = vel.y = 0;
		}
		if (state === 'rest') {
			pose.crouch.t = 0;
			if (mode === 'sit') { if (!seated()) startGlide(seatSpot()); return; }
			const homeless = !spot.el.isConnected || !visible(spot.el);
			if (mode === 'none' || (t > wait && !spot.sit && hopsLeft <= 0)) { move = { then: 'fly' }; enter('windup'); return; }
			if (t > wait || spot.sit || homeless) {
				const next = pickSpot();
				if (!next) { wait = t + 0.5; return; }
				// a long way off (or down from the title bar): fly there
				if (spot.sit || Math.hypot(next.x - pos.x, next.y - pos.y) > 480) { vel.x = 0; vel.y = -220; startGlide(next); return; }
				move = { then: 'hop', next };
				enter('windup');
			}
		} else if (state === 'windup') {
			pose.crouch.t = 1;
			if (t > 0.27) {
				if (move.then === 'fly') { hopsLeft = Math.floor(rand(3, 6)); startFlight(); pose.crouch.t = -0.2; }
				else { hopsLeft--; spot = move.next; spotPoint(spot); startHop(); }
			}
		} else if (state === 'hop') {
			const m = move, s = Math.min(t, m.time), u = s / m.time;
			const e = u * u * (3 - 2 * u); // if the landing spot moved since take-off, bend toward it
			pos.x = m.x + m.vx * s + (spot.x - m.tx) * e;
			pos.y = m.y + m.vy * s + GRAVITY * s * s / 2 + (spot.y - m.ty) * e;
			vel.x = m.vx; vel.y = m.vy + GRAVITY * s;
			if (t > 0.12) pose.crouch.t = 0;
			if (u >= 1) land(vel.y);
		} else if (state === 'glide') {
			const m = move, T = m.time, u = Math.min(t / T, 1), u2 = u * u, u3 = u2 * u;
			const a = 2 * u3 - 3 * u2 + 1, b = (u3 - 2 * u2 + u) * T, c = 3 * u2 - 2 * u3, d = (u3 - u2) * T;
			const endV = spot.sit ? 60 : 170;
			pos.x = a * m.x + b * m.vx + c * spot.x;
			pos.y = a * m.y + b * m.vy + c * spot.y + d * endV;
			const da = (6 * u2 - 6 * u) / T, db = 3 * u2 - 4 * u + 1, dd = 3 * u2 - 2 * u;
			vel.x = da * (m.x - spot.x) + db * m.vx;
			vel.y = da * (m.y - spot.y) + db * m.vy + dd * endV;
			if (u >= 1) land(endV);
			else if (mode === 'sit' && !seated()) startGlide(seatSpot());
		} else if (state === 'fall') {
			pos.x += vel.x * dt;
			pos.y += vel.y * dt + GRAVITY * dt * dt / 2;
			vel.y += GRAVITY * dt;
			pose.crouch.t = 0;
			pose.tilt.t += move.spin * dt;
			if (pos.y > h + 120) { enter('away'); wait = 0.9; }
		} else if (state === 'fly') fly(dt);
	}

	// what's playing. spotify and musickit don't give us the beat, so each song gets its own
	// steady tempo, made from its title
	let song = null;
	function listen() {
		const playing = typeof playbackPaused !== 'undefined' && playbackPaused === false;
		pose.groove.t = playing && (state === 'rest' || state === 'windup') ? 1 : 0;
		const title = document.getElementById('meta_title')?.textContent || '';
		if (title && title !== song) {
			song = title;
			let hash = 0;
			for (const c of title) hash = (hash * 31 + c.charCodeAt(0)) >>> 0;
			pose.bpm.t = 88 + hash % 36;
		}
		return playing;
	}

	function aim(playing) {
		const air = state === 'hop', sitting = spot && spot.sit;
		const settle = state === 'glide' ? 1 - smooth(0.5, 0.95, t / move.time) : 0;
		const fl = state === 'fly' ? 1 : settle;
		const falling = state === 'fall';
		pose.fly.t = falling ? 0.8 : fl; // open mouth, legs and scarf flapping
		// still in his sitting pose as he falls: standing up would lift him first
		pose.sit.t = state === 'fall' || sitting && (state === 'rest' || (state === 'glide' && t / move.time > 0.6)) ? 1 : 0;
		if (state === 'glide') pose.tilt.t = clamp(vel.x / 380, -0.95, 0.95) * settle;
		else if (air) pose.tilt.t = clamp(vel.x / 1100, -0.28, 0.28) * (vel.y < 0 ? 1 : -0.4);
		else if (state === 'windup') pose.tilt.t = move.next ? clamp((move.next.x - pos.x) / 900, -0.14, 0.14) : 0.1;
		else if (state === 'rest') pose.tilt.t = 0;

		const fall = air ? clamp(vel.y / 450, -1, 1) : 0;
		const wave = Math.sin(clock * 9) * 0.1;
		if (falling) { pose.armL.t = 1.9 + Math.sin(clock * 12) * 0.5; pose.armR.t = 1.9 + Math.cos(clock * 12) * 0.5; }
		else if (fl > 0.5) { pose.armR.t = 2.95 + wave; pose.armL.t = 0.25 - wave; }
		else if (air) pose.armL.t = pose.armR.t = 1.15 + fall * 0.95;
		else if (state === 'windup') pose.armL.t = pose.armR.t = 0.95;
		else pose.armL.t = pose.armR.t = 0.42 + Math.sin(clock * 1.7) * 0.05 * (1 - pose.groove.x);
		pose.tuck.t = air ? 1 - Math.abs(fall) : 0;
		pose.kick.t = air ? clamp(-vel.x / 90, -5, 5) : 0;
		pose.nod.t = air ? fall * -1.5 : state === 'windup' ? 1.5 : 0;

		// eyes: where he's going, else the cursor if it moved lately, else a slow look around
		let lx = Math.sin(clock * 0.45) * 0.7, ly = 0;
		if (air || fl > 0.5) { lx = clamp(vel.x / 150, -1, 1); ly = clamp(vel.y / 400, -1, 1); }
		else if (state === 'windup' && move.next) lx = clamp((move.next.x - pos.x) / 80, -1, 1);
		else if (clock - mouse.seen < 2.5) { lx = clamp((mouse.x - pos.x) / 160, -1, 1); ly = clamp((mouse.y - pos.y + 30) / 160, -1, 1); }
		pose.lookX.t = lx; pose.lookY.t = ly;

		if (sitting) pose.scale.t = spot.el === nav ? clamp((nav.getBoundingClientRect().height - 5) / 41, 0.7, 1.25) : 1.25;
		else pose.scale.t = 1;

		// blinks squash the eyes shut; the expression only changes while they're closed
		const want = playing && pose.groove.x > 0.3 ? '^' : 'o';
		if (blink < 0 && (clock > nextBlink || want !== eyes)) blink = 0;
	}

	// --- scarf: a rope pinned at the neck ---
	const SCARF = 4, LINK = 5.2;
	const scarf = Array.from({ length: SCARF }, () => ({ x: 0, y: 0, vx: 0, vy: 0 }));
	let neck = { x: 0, y: 0 };
	function resetScarf() {
		neck = rig().neck;
		scarf.forEach((n, i) => { n.x = neck.x - (i + 1) * LINK; n.y = neck.y; n.vx = vel.x; n.vy = vel.y; });
	}
	function stepScarf(dt) {
		const link = LINK * pose.scale.x;
		const breeze = 105 + Math.sin(clock * 1.3) * 26 + Math.sin(clock * 3.1) * 12; // blows the particles' way
		const drag = Math.exp(-5 * dt);
		for (let i = 0; i < SCARF; i++) {
			const n = scarf[i];
			n.px = n.x; n.py = n.y;
			n.vx = (n.vx - breeze) * drag + breeze;
			n.vy = n.vy * drag + 420 * dt + Math.sin(clock * 11 - i * 1.1) * pose.fly.x * 1400 * dt;
			n.x += n.vx * dt; n.y += n.vy * dt;
		}
		for (let pass = 0; pass < 4; pass++) {
			let a = neck;
			for (let i = 0; i < SCARF; i++) {
				const n = scarf[i], dx = n.x - a.x, dy = n.y - a.y, d = Math.hypot(dx, dy) || 1;
				const off = (d - link) / d;
				if (i === 0) { n.x -= dx * off; n.y -= dy * off; }
				else { n.x -= dx * off * 0.5; n.y -= dy * off * 0.5; a.x += dx * off * 0.5; a.y += dy * off * 0.5; }
				a = n;
			}
		}
		for (const n of scarf) { n.vx = (n.x - n.px) / dt; n.vy = (n.y - n.py) / dt; }
	}

	// --- the rig: pose -> a list of glyphs {ch, x, y, rot, sx, sy, a} in screen space ---
	function rig() {
		const p = pose, s = p.scale.x, sit = clamp(p.sit.x, 0, 1), flying = clamp(p.fly.x, 0, 1);
		// listening is all in the head: the chin dips one way on the beat and comes back. the
		// rest of him keeps still
		const g = p.groove.x;
		const nod = g * Math.pow(0.5 + 0.5 * Math.cos(beat * 2 * Math.PI), 2);
		const crouch = clamp(p.crouch.x, -0.45, 1.25) * (1 - sit * 0.75);
		const breath = Math.sin(clock * 1.9) * 0.35;
		const hipY = mix(-10.5 + crouch * 6.2, -1.5, sit);
		const neckY = hipY - 14 + crouch * 1.6 - breath;

		// body space -> screen: lean about his middle (about the seat when sitting)
		const pivot = mix(-22, 0, sit), tc = Math.cos(p.tilt.x), ts = Math.sin(p.tilt.x);
		const place = (x, y) => ({
			x: pos.x + s * (x * tc - (y - pivot) * ts),
			y: pos.y + s * (pivot + x * ts + (y - pivot) * tc),
		});
		const out = [];
		const put = (ch, x, y, rot = 0, sx = 1, sy = 1, a = 1) => {
			const q = place(x, y);
			out.push({ ch, x: q.x, y: q.y, rot: rot + p.tilt.x, sx: sx * s, sy: sy * s, a });
		};
		// two-part limb from a to b, bending toward `side`
		const bar = sprite('|').inkH;
		const bone = (ax, ay, bx, by) =>
			put('|', (ax + bx) / 2, (ay + by) / 2, Math.atan2(by - ay, bx - ax) - Math.PI / 2, 1, (Math.hypot(bx - ax, by - ay) + 1) / bar);
		const limb = (ax, ay, bx, by, len, side) => {
			const dx = bx - ax, dy = by - ay, d = Math.hypot(dx, dy) || 0.01;
			const bend = Math.sqrt(Math.max(0, len * len - d * d)) / 2 * side;
			const kx = (ax + bx) / 2 + dy / d * bend, ky = (ay + by) / 2 - dx / d * bend;
			bone(ax, ay, kx, ky);
			bone(kx, ky, bx, by);
		};

		for (const side of [-1, 1]) {
			const flutter = flying * Math.sin(clock * 10 + side * 1.2) * 2.2;
			const swing = sit * Math.sin(clock * 1.6 + side * 0.9) * 1.1 * (1 - g);
			const fx = side * mix(5.5, 3.5, flying) + p.kick.x + flutter + swing;
			const fy = mix(mix(0, hipY + 10.5, flying), hipY + 10.3 + swing * side * 0.4, sit) - clamp(p.tuck.x, 0, 1.2) * 4.5;
			limb(side * 3.4, hipY, fx, fy, 11.4, side);
		}
		for (const side of [-1, 1]) {
			const a = (side < 0 ? p.armL : p.armR).x;
			const sx = side * 8.5, sy = neckY + 3.5;
			limb(sx, sy, sx + side * Math.sin(a) * 9.6, sy + Math.cos(a) * 9.6, 10.6, side);
		}
		put('[', -5, hipY - 7); put(':', 0, hipY - 7, 0, 1, 0.8); put(']', 5, hipY - 7);

		// head: turns and dips about the neck
		const ha = nod * 0.1 + clamp(-p.tilt.v * 0.03, -0.25, 0.25) - flying * 0.3;
		const hc = Math.cos(ha), hs = Math.sin(ha), drop = p.nod.x + nod * 1.6;
		const head = (ch, x, y, rot = 0, sx = 1, sy = 1, al = 1) =>
			put(ch, x * hc - y * hs, neckY + drop + x * hs + y * hc, rot + ha, sx, sy, al);
		const HY = -8, lx = p.lookX.x * 2, ly = p.lookY.x * 1.4 + nod * 1.1;
		for (const [ch, x, y, r] of [['.', -15, -7.5, 0], ['-', -9, -11.5, -0.42], ['-', 0, -13.2, 0], ['-', 9, -11.5, 0.42], ['.', 15, -7.5, 0]]) head(ch, x, HY + y, r);
		head('d', -20.5, HY); head('b', 20.5, HY);
		head('(', -13.5, HY); head(')', 13.5, HY);
		const shut = blink < 0 ? 1 : Math.max(0.12, Math.abs(Math.cos(blink * Math.PI)));
		head(eyes, -5.6 + lx, HY - 0.6 + ly, 0, 1, shut);
		head(eyes, 5.6 + lx, HY - 0.6 + ly, 0, 1, shut);
		head('_', lx * 1.15, HY + 3.6 + ly, 0, 0.75, 1, 1 - flying);
		if (flying > 0.02) head('o', lx * 1.15, HY + 3.2 + ly, 0, 0.6, 0.6, flying);
		return { glyphs: out, neck: place(6, neckY + 1.5) };
	}

	function draw() {
		ctx.setTransform(1, 0, 0, 1, 0, 0);
		ctx.clearRect(0, 0, canvas.width, canvas.height);
		const edge = nav && visible(nav) ? nav.getBoundingClientRect().bottom : -99;
		const stamp = (g, layer) => {
			const sp = sprite(g.ch), c = Math.cos(g.rot) * dpr, s = Math.sin(g.rot) * dpr;
			ctx.setTransform(c * g.sx, s * g.sx, -s * g.sy, c * g.sy, g.x * dpr, g.y * dpr);
			const light = 1 - smooth(edge - 4, edge + 4, g.y); // white on the title bar, black below it
			for (const [tone, amount] of [['dark', 1 - light], ['light', light]]) {
				if (amount * g.a < 0.01) continue;
				ctx.globalAlpha = amount * g.a;
				ctx.drawImage(sp[tone][layer], -sp.w / 2, -sp.h / 2, sp.w, sp.h);
			}
		};
		const behind = puffs.map(p => {
			const u = p.age / p.life;
			return { ch: p.ch, x: p.x, y: p.y, rot: p.age * 2, sx: 1 - u * 0.5, sy: 1 - u * 0.5, a: (1 - u) * 0.7 };
		});
		if (state !== 'away') {
			let a = neck;
			const size = pose.scale.x;
			for (const n of scarf) {
				behind.push({ ch: '~', x: (a.x + n.x) / 2, y: (a.y + n.y) / 2, rot: Math.atan2(n.y - a.y, n.x - a.x), sx: size * 0.8, sy: size, a: 1 });
				a = n;
			}
		}
		const body = state === 'away' ? [] : rig().glyphs;
		// every halo first, so one glyph's halo never eats its neighbour's ink
		for (const part of [behind, body]) {
			for (const g of part) stamp(g, 'halo');
			for (const g of part) stamp(g, 'ink');
		}
		ctx.globalAlpha = 1;
	}

	let last = 0, scrolled = window.scrollY;
	function frame(now) {
		requestAnimationFrame(frame);
		const dt = PACE * Math.min((now - last) / 1000 || 0.016, 0.05); // a hidden tab resumes, not catches up
		last = now;
		clock += dt;
		checkPage();

		// he lives in the page, so scrolling carries all of him along exactly
		const dy = window.scrollY - scrolled;
		if (dy) {
			scrolled = window.scrollY;
			for (const p of [pos, neck, ...scarf, ...puffs]) p.y -= dy;
			if (move && 'y' in move) { move.y -= dy; if ('ty' in move) move.ty -= dy; }
		}

		const playing = listen();
		if (REDUCED) { still(); return; }

		act(dt);
		aim(playing);
		// sub-steps keep stiff springs stable. they divide the real frame time exactly, so motion
		// per frame always matches the time that passed
		const n = Math.max(1, Math.ceil(dt * 240)), step = dt / n;
		const before = neck;
		for (let i = 0; i < n; i++) {
			for (const s of springs) { s.v += ((s.t - s.x) * s.k - s.v * s.c) * step; s.x += s.v * step; }
		}
		beat += dt * pose.bpm.x / 60;
		if (blink >= 0) {
			const was = blink;
			blink += dt / 0.2;
			if (was < 0.5 && blink >= 0.5) eyes = playing && pose.groove.x > 0.3 ? '^' : 'o';
			if (blink >= 1) { blink = -1; nextBlink = clock + rand(1.8, 5); }
		}
		const after = rig().neck;
		for (let i = 1; i <= n; i++) {
			neck = { x: mix(before.x, after.x, i / n), y: mix(before.y, after.y, i / n) };
			stepScarf(step);
		}
		for (let i = puffs.length - 1; i >= 0; i--) {
			const p = puffs[i];
			p.age += dt; p.x += p.vx * dt; p.y += p.vy * dt;
			p.vx *= Math.exp(-3 * dt); p.vy *= Math.exp(-3 * dt);
			if (p.age > p.life) puffs.splice(i, 1);
		}
		// particles.js: nearby particles fall in alongside him while he flies
		window.mascotWake = state === 'fly' ? { x: pos.x, y: pos.y - 20, vx: vel.x * PACE / 60, vy: vel.y * PACE / 60 } : null;
		draw();
	}

	// prefers-reduced-motion: he's there, standing or sitting, and doesn't move
	function still() {
		if (mode === 'none') { state = 'away'; spot = null; }
		else if (!spot || (mode === 'sit' ? !seated() : spot.sit) || !spot.el.isConnected || !visible(spot.el)) {
			spot = mode === 'sit' ? seatSpot() : pickSpot();
			state = spot ? 'rest' : 'away';
		}
		if (spot) {
			spotPoint(spot);
			pos.x = spot.x; pos.y = spot.y;
			clock = 0; nextLook = 0; emptySince = -1;
			aim(false);
			blink = -1; pose.groove.t = 0; pose.lookX.t = pose.lookY.t = 0;
			for (const s of springs) { s.x = s.t; s.v = 0; }
			neck = rig().neck;
			scarf.forEach((n, i) => { n.x = neck.x - 3 * (i + 1); n.y = neck.y + 3.5 * (i + 1); });
		}
		draw();
	}

	resize();
	window.addEventListener('resize', resize);
	window.addEventListener('mousemove', e => { mouse.x = e.clientX; mouse.y = e.clientY; mouse.seen = clock; }, { passive: true });
	// the slider is rebuilt with the page, so listen on the document and compare with its last value
	const volumes = new WeakMap();
	document.addEventListener('input', e => {
		if (e.target.id !== 'volume') return;
		const before = volumes.get(e.target) ?? +e.target.defaultValue, now = +e.target.value;
		volumes.set(e.target, now);
		if (now > before && state === 'rest' && seated() && !REDUCED) fallOff();
	});
	requestAnimationFrame(frame);
	// for poking at from the console
	window.mascot = { get info() { return { state, mode, x: pos.x, y: pos.y, vx: vel.x, vy: vel.y, tilt: pose.tilt.x, groove: pose.groove.x, perch: spot && (spot.el.id || spot.el.className || spot.el.tagName) }; } };
})();
