const activeTimers = []
const sleep = (ms) => new Promise(resolve => setTimeout(resolve, ms));
let tracklistHasNext = true;
let reloadTracklist = null; // set by loadSharedlist: clears and refetches the track table
let currentRole = '';       // the signed-in user's role on the open sharedlist
let currentUser = null;
let welcomeHtml = '';
let spotifyPlayer = null;
let spotifyDeviceId = null;

// a small themed spinner with a label, for waits long enough to notice. a stopgap: the slow
// paths (playlist import, spotify round trips) should get faster themselves.
function spinner(text) {
	const el = document.createElement('div');
	el.className = 'spinner';
	el.textContent = text;
	return el;
}

// a full-page "working on it" layer, for actions that navigate when done
function showBusy(text) {
	hideBusy();
	const layer = document.createElement('div');
	layer.id = 'busy_overlay';
	layer.className = 'busy_overlay';
	layer.appendChild(spinner(text));
	document.body.appendChild(layer);
}
function hideBusy() { document.getElementById('busy_overlay')?.remove(); }

// spotify sends playlist names/descriptions with HTML entities ("&amp;"); decode to plain text.
// DOMParser doesn't run scripts or load resources, and textContent keeps the result as text.
function decodeEntities(str) {
	if (!str) return '';
	return new DOMParser().parseFromString(str, 'text/html').documentElement.textContent;
}

function escapeHtml(str) {
	return String(str ?? '').replace(/[&<>"']/g, c => ({
		'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
	}[c]));
}

// Fresh access token from our backend (it refreshes with the stored refresh token as needed).
async function fetchSpotifyToken() {
	const res = await fetch('/api/spotify_token', { cache: 'no-store' });
	if (!res.ok) return null;
	const data = await res.json();
	return data.access_token || null;
}

// spotify's web playback SDK only supports desktop browsers. phones (and iPads, which report a
// desktop user agent but have touch points) get an "open in spotify" hand-off instead.
const webPlaybackSupported = !(/Android|iPhone|iPad|iPod|Mobile/i.test(navigator.userAgent)
	|| (/Macintosh/.test(navigator.userAgent) && navigator.maxTouchPoints > 1));

window.onSpotifyWebPlaybackSDKReady = async () => {
	if (!webPlaybackSupported) return;
	// not signed in / no spotify link yet: skip, the player is created on demand later
	if (!(await fetchSpotifyToken())) return;
	initSpotifyPlayer();
};

function initSpotifyPlayer() {
	if (spotifyPlayer || typeof Spotify === 'undefined') return;
	spotifyPlayer = new Spotify.Player({
		name: 'sharedlist',
		getOAuthToken: async cb => { cb(await fetchSpotifyToken()); },
		volume: 0.5
	});
	spotifyPlayer.addListener('ready', ({ device_id }) => { spotifyDeviceId = device_id; });
	spotifyPlayer.addListener('not_ready', () => { spotifyDeviceId = null; });
	spotifyPlayer.addListener('initialization_error', e => console.error('spotify init error', e.message));
	spotifyPlayer.addListener('authentication_error', e => console.error('spotify auth error', e.message));
	spotifyPlayer.addListener('account_error', e => {
		console.error('spotify account error (Premium required)', e.message);
		const sel = document.getElementById('selected');
		if (sel) sel.textContent = 'spotify premium is required for playback';
	});
	spotifyPlayer.addListener('player_state_changed', renderPlayerState);
	spotifyPlayer.addListener('playback_error', e => console.error('spotify playback error', e.message));
	spotifyPlayer.connect();
}

function fmtTime(ms) {
	const s = Math.floor((ms || 0) / 1000);
	return `${Math.floor(s / 60)}:${String(s % 60).padStart(2, '0')}`;
}

let seekTimer = null;
let seeking = false;
let playbackPos = 0;
let playbackDur = 0;
let playbackStamp = 0;
let playbackPaused = true;

// With a single-uri context the SDK ends in a paused, position 0 state whose
// previous_tracks contains the track that just finished. Fire once per finish.
let advancedFrom = null;
function maybeAutoAdvance(state) {
	const cur = state.track_window.current_track;
	const ended = state.paused && state.position === 0
		&& state.track_window.previous_tracks.some(p => p.id === cur.id);
	if (ended && advancedFrom !== cur.id) {
		advancedFrom = cur.id;
		selectAdjacentTrack(1);
	} else if (!state.paused) {
		advancedFrom = null;
	}
}

// in-browser player (SDK) state -> the shared now-playing view
function renderPlayerState(state) {
	if (!document.getElementById('art') || !state) return; // not on the sharedlist page
	if (playbackMode !== 'browser') return; // a remote device is in charge
	maybeAutoAdvance(state);
	const t = state.track_window.current_track;
	renderNowPlaying({
		id: t.id, name: t.name, artists: t.artists.map(a => a.name).join(', '), album: t.album.name,
		image: t.album.images[0] && t.album.images[0].url,
		paused: state.paused, position: state.position, duration: state.duration,
	});
}

// one view for both playback modes: art, titles, play/pause icon, seek bar, highlighted row
function renderNowPlaying(np) {
	const art = document.getElementById('art');
	if (!art) return;
	art.hidden = !np.image;
	if (np.image) art.src = np.image;
	document.getElementById('meta_title').textContent = np.name;
	document.getElementById('meta_artist').textContent = np.artists;
	document.getElementById('meta_album').textContent = np.album;
	document.getElementById('btn_toggle').textContent = np.paused ? '\u25B6\uFE0E' : '\u23F8\uFE0E';

	playbackPos = np.position;
	playbackDur = np.duration;
	playbackStamp = Date.now();
	playbackPaused = np.paused;
	document.getElementById('seek').max = np.duration;
	document.getElementById('time_dur').textContent = fmtTime(np.duration);
	tickSeek();
	if (!seekTimer) seekTimer = setInterval(tickSeek, 500);

	// keep the highlighted row on whatever is playing (a remote device advances on its own)
	if (np.id) {
		const tbody = document.querySelector('.tracklist tbody');
		const row = tbody && [...tbody.querySelectorAll('tr.tracklist_item')]
			.find(r => r.querySelector('.spotify_id')?.textContent === np.id || r.querySelector('.apple_id')?.textContent === np.id);
		if (row && !row.classList.contains('row-selected')) {
			tbody.querySelectorAll('.row-selected').forEach(r => r.classList.remove('row-selected'));
			row.classList.add('row-selected');
		}
	}
}

// --- remote playback (spotify connect) ---
// spotify's web player is desktop only. instead of playing in the page, tell one of the user's
// spotify devices (the app on this phone, a speaker, another computer) what to play, and drive
// it through the web API. "browser" = the in-page SDK player, "remote" = a connect device.
let playbackMode = webPlaybackSupported ? 'browser' : 'remote';
let remoteDevice = null;     // { id, name } of the chosen connect device
let remotePollTimer = null;
const REMOTE_QUEUE = 50;     // tracks handed to the device per tap: it plays through our list
const REMOTE_POLL_MS = 3000;

// status 0 = couldn't reach spotify (offline, blocked); callers treat it like any failure
async function spotifyApi(path, { method = 'GET', body } = {}) {
	try {
		const token = await fetchSpotifyToken();
		if (!token) return { status: 401, ok: false, data: null };
		const res = await fetch(`https://api.spotify.com/v1/${path}`, {
			method,
			headers: { 'Authorization': `Bearer ${token}`, ...(body ? { 'Content-Type': 'application/json' } : {}) },
			body: body ? JSON.stringify(body) : undefined,
		});
		const data = res.status === 204 ? null : await res.json().catch(() => null);
		return { status: res.status, ok: res.ok, data };
	} catch (err) {
		console.error('spotify request failed', path, err);
		return { status: 0, ok: false, data: null };
	}
}

async function listDevices() {
	const r = await spotifyApi('me/player/devices');
	// our own in-page player shows up here too; it's offered separately as "this browser"
	return r.ok ? (r.data?.devices || []).filter(d => !d.is_restricted && d.id !== spotifyDeviceId) : [];
}

// whatever is already playing, else this phone's app, else the only device there is
function pickDevice(devices) {
	return devices.find(d => d.is_active)
		|| devices.find(d => d.type === 'Smartphone')
		|| (devices.length === 1 ? devices[0] : null);
}

function setDeviceLabel() {
	const btn = document.getElementById('btn_device');
	if (!btn) return;
	const name = playbackMode === 'apple' ? 'apple music'
		: playbackMode === 'browser' ? 'this browser' : (remoteDevice ? remoteDevice.name : 'choose device');
	btn.textContent = `on: ${name} \u25BE`;
}

function showNoDevice(trackId) {
	const title = document.getElementById('selected');
	title.textContent = 'open spotify on this device, then tap the track again';
	if (trackId) {
		const link = document.createElement('a');
		link.className = 'open_in_service';
		link.href = `https://open.spotify.com/track/${encodeURIComponent(trackId)}`;
		link.target = '_blank';
		link.rel = 'noopener';
		link.textContent = 'open in spotify \u2197';
		title.append(' \u00b7 ', link);
	}
}

// the tapped row and the rows after it, as spotify ids
// a row's id on one service ("" when the track isn't on it)
const rowId = (row, service) => row.querySelector(service === 'apple' ? '.apple_id' : '.spotify_id')?.textContent || '';

// the tapped row and the rows after it, as ids on `service` (rows not on it are skipped)
function queueFromRow(row, service = 'spotify') {
	const rows = [...row.parentElement.querySelectorAll('tr.tracklist_item')];
	return rows.slice(rows.indexOf(row), rows.indexOf(row) + REMOTE_QUEUE)
		.map(r => rowId(r, service))
		.filter(Boolean);
}

// --- apple music playback (MusicKit JS, in the page) ---
// users whose default service is apple music play through MusicKit; everyone else through
// spotify (the in-page player, or a connect device on phones).
function playbackService() {
	return currentUser?.default_service === 'apple' && currentUser?.services?.apple?.linked ? 'apple' : 'spotify';
}

let appleMusic = null;
let appleEventsBound = false;

async function appleInstance() {
	const music = await prepareAppleMusic();
	appleMusic = music;
	if (!appleEventsBound) {
		appleEventsBound = true;
		const update = () => renderAppleState();
		music.addEventListener('playbackStateDidChange', update);
		music.addEventListener('nowPlayingItemDidChange', update);
		music.addEventListener('mediaPlaybackError', e => {
			console.error('apple music playback error', e);
			const sel = document.getElementById('selected');
			if (sel) sel.textContent = "apple music couldn't play that track";
		});
	}
	return music;
}

function renderAppleState() {
	if (playbackMode !== 'apple' || !appleMusic) return;
	const item = appleMusic.nowPlayingItem;
	if (!item) return;
	const attrs = item.attributes || {};
	const art = attrs.artwork?.url ? attrs.artwork.url.replace('{w}', '300').replace('{h}', '300') : '';
	const playing = appleMusic.playbackState === MusicKit.PlaybackStates.playing;
	const durationMs = (appleMusic.currentPlaybackDuration || 0) * 1000 || attrs.durationInMillis || 0;
	renderNowPlaying({
		id: item.id, name: attrs.name || item.title || '', artists: attrs.artistName || '', album: attrs.albumName || '',
		image: art, paused: !playing, position: (appleMusic.currentPlaybackTime || 0) * 1000, duration: durationMs,
	});
	const sel = document.getElementById('selected');
	if (sel && playing) sel.textContent = `${attrs.name || ''} - ${attrs.artistName || ''}`;
}

async function applePlay(ids) {
	const title = document.getElementById('selected');
	try {
		const music = await appleInstance();
		// a browser that hasn't approved apple music yet (a new device) asks once, from this click
		if (!music.isAuthorized) await music.authorize();
		await music.setQueue({ songs: ids, startWith: 0 });
		await music.play();
	} catch (err) {
		console.error('apple music playback failed', err);
		if (isAppleAuthError(err)) {
			await forgetAppleMusicSignIn();
			title.textContent = "apple music's sign-in on this browser expired. tap the track again to sign in.";
			return;
		}
		title.textContent = "apple music couldn't start playing";
		const storefront = (currentUser?.services?.apple?.region || 'us').toLowerCase();
		if (ids[0]) {
			const link = document.createElement('a');
			link.className = 'open_in_service';
			link.href = `https://music.apple.com/${storefront}/song/${encodeURIComponent(ids[0])}`;
			link.target = '_blank';
			link.rel = 'noopener';
			link.textContent = 'open in apple music \u2197';
			title.append(' \u00b7 ', link);
		}
	}
}

async function appleCommand(fn) {
	if (!appleMusic) return;
	try { await fn(appleMusic); } catch (err) { console.error('apple music command failed', err); }
	renderAppleState();
}

async function remotePlay(ids) {
	const title = document.getElementById('selected');
	for (let attempt = 0; attempt < 2; attempt++) {
		if (!remoteDevice) {
			const device = pickDevice(await listDevices());
			if (!device) { showNoDevice(ids[0]); return; }
			remoteDevice = { id: device.id, name: device.name };
			setDeviceLabel();
		}
		const r = await spotifyApi(`me/player/play?device_id=${encodeURIComponent(remoteDevice.id)}`, {
			method: 'PUT', body: { uris: ids.map(id => `spotify:track:${id}`) },
		});
		if (r.ok) { pollRemoteSoon(); return; }
		if (r.status === 404) { remoteDevice = null; continue; } // device went away: pick again once
		if (r.status === 403) { title.textContent = 'spotify premium is required to control playback'; return; }
		if (r.status === 401) { title.textContent = 'connect spotify on the home page to play tracks'; return; }
		if (r.status === 0) { title.textContent = "couldn't reach spotify, check your connection"; return; }
		title.textContent = 'could not start playback on that device';
		return;
	}
	showNoDevice(ids[0]);
}

async function remoteCommand(path, method, body) {
	if (!remoteDevice) return;
	const sep = path.includes('?') ? '&' : '?';
	const r = await spotifyApi(`${path}${sep}device_id=${encodeURIComponent(remoteDevice.id)}`, { method, body });
	if (r.status === 404) { remoteDevice = null; setDeviceLabel(); }
	pollRemoteSoon();
}

function pollRemoteSoon() {
	setTimeout(pollRemote, 700); // give the device a moment to act on the command
	startRemotePolling();
}

function startRemotePolling() {
	if (!remotePollTimer) remotePollTimer = setInterval(pollRemote, REMOTE_POLL_MS);
}

function stopRemotePolling() {
	clearInterval(remotePollTimer);
	remotePollTimer = null;
}

async function pollRemote() {
	if (playbackMode !== 'remote' || !document.getElementById('art')) { stopRemotePolling(); return; }
	if (document.hidden) return; // nothing to update while the tab isn't visible
	const r = await spotifyApi('me/player');
	if (!r.ok || !r.data || !r.data.item) return; // 204: nothing playing anywhere
	const s = r.data;
	if (s.device && s.device.id && (!remoteDevice || remoteDevice.id !== s.device.id)) {
		remoteDevice = { id: s.device.id, name: s.device.name }; // switched in the app itself
		setDeviceLabel();
	}
	const item = s.item;
	renderNowPlaying({
		id: item.id, name: item.name, artists: (item.artists || []).map(a => a.name).join(', '),
		album: item.album?.name || '', image: item.album?.images?.[0]?.url,
		paused: !s.is_playing, position: s.progress_ms || 0, duration: item.duration_ms || 0,
	});
	if (s.is_playing) {
		const sel = document.getElementById('selected');
		if (sel) sel.textContent = `${item.name} - ${(item.artists || []).map(a => a.name).join(', ')}`;
	}
}

document.addEventListener('visibilitychange', () => { if (!document.hidden && playbackMode === 'remote') pollRemote(); });

// --- device picker ---
async function toggleDeviceMenu() {
	const menu = document.getElementById('device_menu');
	if (!menu) return;
	if (!menu.hidden) { menu.hidden = true; return; }
	if (playbackMode === 'apple') {
		menu.innerHTML = '';
		const hint = document.createElement('div');
		hint.className = 'device_hint';
		hint.textContent = 'playing through apple music in this page. to use spotify instead, change your default service in settings.';
		const go = document.createElement('button');
		go.type = 'button';
		go.textContent = 'open settings';
		go.addEventListener('click', () => { menu.hidden = true; navigate('#/settings'); });
		menu.append(hint, go);
		menu.hidden = false;
		return;
	}
	menu.innerHTML = '<div class="device_hint">looking for devices...</div>';
	menu.hidden = false;
	const devices = await listDevices();
	menu.innerHTML = '';
	const add = (label, active, onPick) => {
		const b = document.createElement('button');
		b.type = 'button';
		b.textContent = label;
		b.classList.toggle('active', active);
		b.addEventListener('click', () => { menu.hidden = true; onPick(); });
		menu.appendChild(b);
	};
	if (webPlaybackSupported) add('this browser', playbackMode === 'browser', useBrowserPlayback);
	devices.forEach(d => add(`${d.name} (${d.type.toLowerCase()})`,
		playbackMode === 'remote' && remoteDevice?.id === d.id, () => useRemoteDevice(d)));
	if (!devices.length) {
		const hint = document.createElement('div');
		hint.className = 'device_hint';
		hint.textContent = 'no other devices. open spotify on your phone or speaker, then check again.';
		menu.appendChild(hint);
	}
	add('check again', false, () => toggleDeviceMenu());
}

// move whatever is playing over to the chosen device
async function useRemoteDevice(d) {
	if (spotifyPlayer && playbackMode === 'browser') spotifyPlayer.pause().catch(() => {});
	playbackMode = 'remote';
	remoteDevice = { id: d.id, name: d.name };
	setDeviceLabel();
	await spotifyApi('me/player', { method: 'PUT', body: { device_ids: [d.id], play: !playbackPaused } });
	pollRemoteSoon();
}

async function useBrowserPlayback() {
	stopRemotePolling();
	playbackMode = 'browser';
	setDeviceLabel();
	initSpotifyPlayer();
	const deviceId = await waitForDevice();
	if (deviceId) await spotifyApi('me/player', { method: 'PUT', body: { device_ids: [deviceId], play: !playbackPaused } });
}

function tickSeek() {
	const seek = document.getElementById('seek');
	if (!seek) { clearInterval(seekTimer); seekTimer = null; return; }
	if (seeking) return;
	const pos = Math.min(playbackDur, playbackPos + (playbackPaused ? 0 : Date.now() - playbackStamp));
	seek.value = pos;
	document.getElementById('time_pos').textContent = fmtTime(pos);
}

// We start playback with a single uri, so the SDK has no queue to skip through.
// Instead "click" the neighbouring row, which goes through the normal play path.
async function selectAdjacentTrack(dir, retried = false) {
	const tbody = document.querySelector('.tracklist tbody');
	if (!tbody) return;
	const current = tbody.querySelector('.row-selected');
	// step over rows that can't play here (greyed out: not on spotify)
	const step = r => (dir > 0 ? r.nextElementSibling : r.previousElementSibling);
	let target = current ? step(current) : tbody.querySelector('tr.tracklist_item');
	while (target && target.classList.contains('unavailable')) target = step(target);
	if (target && target.classList.contains('tracklist_item')) {
		target.click();
		target.scrollIntoView({ block: 'nearest' });
		return;
	}
	// end of the loaded batch: nudge the scroll-loader and try once more
	if (dir > 0 && !retried && current && tracklistHasNext) {
		current.scrollIntoView({ block: 'nearest' });
		await sleep(1000);
		return selectAdjacentTrack(dir, true);
	}
}

function fmtRuntime(ms) {
	const mins = Math.round((ms || 0) / 60000);
	return mins >= 60 ? `${Math.floor(mins / 60)}h ${mins % 60}m` : `${mins}m`;
}

async function loadSharedlistInfo(sharedlistId) {
	try {
		const res = await fetch(`/api/sharedlist_info?sharedlist_id=${sharedlistId}`);
		if (res.status === 401) { handleUnauthorized(res); return; }
		if (!res.ok) return;
		const info = await res.json();
		const set = (id, text) => { const el = document.getElementById(id); if (el) el.textContent = text; };
		set('info_name', decodeEntities(info.name) || 'untitled sharedlist');
		set('info_description', decodeEntities(info.description));
		set('info_owner', info.owner);
		set('info_origin_owner', info.origin_owner || '-');
		set('info_origin_label', `${SERVICE_NAMES[info.origin_type] || info.origin_type || 'origin'} playlist by`);
		set('info_tracks', info.track_count);
		set('info_runtime', fmtRuntime(info.total_ms));
		// sqlite current_timestamp is UTC "YYYY-MM-DD HH:MM:SS"
		set('info_created', info.created_at ? info.created_at.split(' ')[0] : '');
		const cover = document.getElementById('info_cover');
		if (cover && info.image_url) { cover.src = info.image_url; cover.hidden = false; }
		currentRole = info.role || '';
		const addBtn = document.getElementById('btn_add');
		if (addBtn) addBtn.hidden = currentRole !== 'owner' && currentRole !== 'editor';
	} catch (err) {
		console.error('Error fetching sharedlist info:', err);
	}
}

// --- members / invites ---

const SIDEBAR_PANELS = ['metadata', 'members', 'add', 'changes'];

function showSidebarPanel(which) {
	SIDEBAR_PANELS.forEach(name => {
		const panel = document.getElementById(`panel_${name}`);
		const btn = document.getElementById(`btn_${name}`);
		if (!panel || !btn) return;
		panel.hidden = name !== which;
		btn.classList.toggle('active', name === which);
	});
}

function bindSidebar(sharedlistId) {
	document.getElementById('btn_metadata').addEventListener('click', () => showSidebarPanel('metadata'));
	document.getElementById('btn_members').addEventListener('click', () => {
		showSidebarPanel('members');
		loadMembers(sharedlistId);
	});
	document.getElementById('btn_invite').addEventListener('click', () => createInvite(sharedlistId));
	document.getElementById('btn_revoke').addEventListener('click', () => revokeInvites(sharedlistId));
	document.getElementById('btn_leave').addEventListener('click', () => {
		if (!currentUser) return;
		if (!confirm('leave this sharedlist? you will need a new invite to rejoin.')) return;
		removeMember(sharedlistId, currentUser.id, true);
	});
	document.getElementById('invite_link').addEventListener('focus', e => e.target.select());
	document.getElementById('btn_add').addEventListener('click', () => {
		showSidebarPanel('add');
		document.getElementById('search_input').focus();
	});
	document.getElementById('btn_changes').addEventListener('click', () => {
		showSidebarPanel('changes');
		loadSuggestions(sharedlistId);
		loadActivity(sharedlistId);
	});
	fillRoleToggle(document.getElementById('invite_role'), 'editor', null);
	document.getElementById('search_form').addEventListener('submit', e => {
		e.preventDefault();
		runSearch(sharedlistId);
	});
	showSidebarPanel('metadata');
	loadSuggestions(sharedlistId); // fills the pending count on the changes tab
}

// editor | viewer picker in the site's style (a native <select> opens an OS-styled menu).
// the current value lives in data-value; onChange fires only on a real change.
function roleToggle(current, onChange) {
	const wrap = document.createElement('div');
	wrap.className = 'role_toggle';
	fillRoleToggle(wrap, current, onChange);
	return wrap;
}

// options: [{ value, label, disabled }]; defaults to the editor | viewer roles
function fillRoleToggle(wrap, current, onChange, options = [{ value: 'editor' }, { value: 'viewer' }]) {
	wrap.innerHTML = '';
	wrap.dataset.value = current;
	options.forEach(opt => {
		const b = document.createElement('button');
		b.type = 'button';
		b.textContent = opt.label || opt.value;
		b.dataset.value = opt.value;
		b.disabled = !!opt.disabled;
		b.classList.toggle('active', opt.value === current);
		b.addEventListener('click', () => {
			if (wrap.dataset.value === opt.value) return;
			wrap.dataset.value = opt.value;
			[...wrap.children].forEach(c => c.classList.toggle('active', c.dataset.value === opt.value));
			if (onChange) onChange(opt.value);
		});
		wrap.appendChild(b);
	});
}

// --- linked services (spotify / apple music) ---

const linkedServices = () => Object.entries(currentUser?.services || {}).filter(([, s]) => s.linked).map(([name]) => name);
const appleAvailable = () => !!currentUser?.services?.apple?.available;

// MusicKit JS + a short-lived developer token, loaded ahead of time: apple's sign-in is a popup,
// and browsers only allow popups straight from a click, so the click mustn't wait on the network.
let musicKitReady = null;
let musicKitInstance = null; // set once configured, so a click can use it without waiting
function prepareAppleMusic() {
	if (musicKitReady) return musicKitReady;
	musicKitReady = (async () => {
		const res = await fetch('/api/apple/developer_token', { cache: 'no-store' });
		if (!res.ok) throw new Error('apple music is not available');
		const { token } = await res.json();
		if (!window.MusicKit) {
			await new Promise((resolve, reject) => {
				document.addEventListener('musickitloaded', resolve, { once: true });
				const s = document.createElement('script');
				s.src = 'https://js-cdn.music.apple.com/musickit/v3/musickit.js';
				s.async = true;
				s.onerror = () => reject(new Error('could not load apple musickit'));
				document.head.appendChild(s);
			});
		}
		musicKitInstance = await MusicKit.configure({ developerToken: token, app: { name: 'sharedlist', build: '1.0.0' } });
		return musicKitInstance;
	})();
	musicKitReady.catch(() => { musicKitReady = null; }); // let a later attempt retry
	return musicKitReady;
}

// apple's popup -> a music user token -> the server checks it with apple and stores it encrypted
async function connectApple(hint) {
	const say = text => { if (hint) hint.textContent = text; };
	try {
		say('opening apple music sign-in...');
		// no waiting before the popup when MusicKit is already set up: browsers only allow popups
		// straight from a click
		const music = musicKitInstance || await prepareAppleMusic();
		// already approved in this browser: use it, no popup. otherwise apple's sign-in
		const reused = !!(music.isAuthorized && music.musicUserToken);
		const musicUserToken = reused ? music.musicUserToken : await music.authorize();
		if (!musicUserToken) { say('apple music sign-in was cancelled.'); return false; }
		const res = await fetch('/api/apple/link', {
			method: 'POST',
			headers: { 'Content-Type': 'application/json' },
			body: JSON.stringify({ music_user_token: musicUserToken })
		});
		const data = await res.json().catch(() => ({}));
		if (!res.ok && reused && res.status === 400) {
			// the sign-in this browser had saved is one apple no longer accepts: drop it, so the next
			// click is a fresh apple sign-in instead of the same rejected token again
			await forgetAppleMusicSignIn();
			say("the apple music sign-in saved in this browser had expired. it's been cleared: tap connect again to sign in fresh.");
			return false;
		}
		if (!res.ok) { say(data.error || 'could not link apple music.'); return false; }
		currentUser = await fetchMe();
		say('apple music connected.');
		return true;
	} catch (err) {
		console.error('apple music sign-in failed', err);
		// say what apple said: "cancelled" alone hid every real failure
		const detail = err?.errorCode || err?.message || err?.name || String(err || '');
		if (isAppleAuthError(err)) {
			await forgetAppleMusicSignIn();
			say(`apple music didn't accept the saved sign-in (${detail}). it's been cleared: tap connect again to sign in fresh.`);
		} else {
			say(`apple music sign-in failed${detail ? ` (${detail})` : ''}. try again, or sign out and back in.`);
		}
		return false;
	}
}

// MusicKit keeps its apple music sign-in in this browser, apart from our accounts: forget it
// whenever our account changes, so the next person here can't inherit the last one's apple music
async function forgetAppleMusicSignIn() {
	try {
		const music = musicKitInstance || (window.MusicKit && MusicKit.getInstance && MusicKit.getInstance());
		if (music && music.isAuthorized) await music.unauthorize();
	} catch (err) {
		// apple can refuse the sign-out (webPlayerLogout 403) when the stored sign-in is already bad
		console.error('could not clear apple music sign-in', err);
	}
	// MusicKit keeps its sign-in in this site's localStorage under "music.*" keys. clear them too,
	// so a sign-in apple has stopped accepting can't stick around after a refused sign-out
	try {
		Object.keys(localStorage).filter(k => k.startsWith('music.')).forEach(k => localStorage.removeItem(k));
	} catch (e) {}
}

// apple refused the stored sign-in (it expired or was revoked): MusicKit can't recover by itself
const isAppleAuthError = err => /AUTHORIZATION_ERROR|unauthori[sz]ed|storefront country code/i.test(
	`${err?.errorCode || ''} ${err?.message || ''} ${err?.name || ''}`);

async function disconnectService(service, hint) {
	if (!confirm(`disconnect ${SERVICE_NAMES[service]}? you can connect it again any time.`)) return false;
	const res = await fetch(`/api/services/${service}`, { method: 'DELETE' });
	if (res.status === 401) { handleUnauthorized(res); return false; }
	if (!res.ok) { if (hint) hint.textContent = `could not disconnect ${SERVICE_NAMES[service]}.`; return false; }
	if (service === 'spotify' && spotifyPlayer) { spotifyPlayer.disconnect(); spotifyPlayer = null; spotifyDeviceId = null; }
	if (service === 'apple') await forgetAppleMusicSignIn();
	currentUser = await fetchMe();
	if (hint) hint.textContent = `${SERVICE_NAMES[service]} disconnected.`;
	return true;
}

function renderHomeServices() {
	const linked = linkedServices();
	const connect = document.getElementById('services_connect');
	const status = document.getElementById('services_linked');
	if (!connect || !status) return;
	connect.hidden = linked.length > 0;
	status.hidden = linked.length === 0;
	document.getElementById('services_status').textContent =
		linked.map(s => SERVICE_NAMES[s]).join(' + ') + ' connected \u00b7';
	// importing playlists is spotify-only for now
	document.getElementById('home_playlists_link').hidden = !linked.includes('spotify');
	const appleBtn = document.getElementById('home_apple_connect');
	appleBtn.hidden = !appleAvailable();
	if (appleAvailable() && !linked.includes('apple')) {
		prepareAppleMusic().catch(() => {});
		appleBtn.onclick = async () => {
			if (await connectApple(document.getElementById('home_hint'))) renderHomeServices();
		};
	}
}

async function loadSettings() {
	currentUser = (await fetchMe()) || currentUser;
	if (!currentUser) return;
	const hint = document.getElementById('settings_hint');
	const account = document.getElementById('settings_account');
	if (account) account.textContent = `signed in as ${currentUser.username}`;
	const services = currentUser.services || {};

	['spotify', 'apple'].forEach(name => {
		const s = services[name] || {};
		const status = document.getElementById(`status_${name}`);
		const connectBtn = document.getElementById(`btn_${name}_connect`);
		const disconnectBtn = document.getElementById(`btn_${name}_disconnect`);
		const unavailable = name === 'apple' && !appleAvailable();
		if (s.linked) {
			const who = s.display_name ? ` as ${s.display_name}` : '';
			// apple's region is the storefront (catalog) you're in; spotify's is the account country
			const region = !s.region ? '' : ` \u00b7 ${s.region.toLowerCase()}${name === 'apple' ? ' store' : ''}`;
			status.textContent = `connected${who}${region}`;
		} else {
			status.textContent = unavailable ? 'not available on this server yet' : 'not connected';
		}
		connectBtn.hidden = !!s.linked || unavailable;
		disconnectBtn.hidden = !s.linked;
		disconnectBtn.onclick = async () => { if (await disconnectService(name, hint)) loadSettings(); };
	});
	document.getElementById('btn_spotify_connect').onclick = () => spotifyAuthLaunch();
	if (appleAvailable() && !services.apple?.linked) {
		prepareAppleMusic().catch(() => {});
		document.getElementById('btn_apple_connect').onclick = async () => { if (await connectApple(hint)) loadSettings(); };
	}

	const linked = linkedServices();
	fillRoleToggle(document.getElementById('default_service'), currentUser.default_service || '', async service => {
		const res = await fetch('/api/settings', {
			method: 'PUT',
			headers: { 'Content-Type': 'application/json' },
			body: JSON.stringify({ default_service: service })
		});
		const data = await res.json().catch(() => ({}));
		hint.textContent = res.ok ? `${SERVICE_NAMES[service]} is now your default.` : (data.error || 'could not save that.');
		loadSettings();
	}, ['spotify', 'apple'].map(s => ({ value: s, label: SERVICE_NAMES[s], disabled: !linked.includes(s) })));
}

// --- add tracks: search the user's own service ---

const SERVICE_NAMES = { spotify: 'spotify', apple: 'apple music' };

async function runSearch(sharedlistId) {
	const input = document.getElementById('search_input');
	const hint = document.getElementById('search_hint');
	const list = document.getElementById('search_results');
	const q = input.value.trim();
	if (!q) return;
	hint.textContent = '';
	list.innerHTML = '';
	list.appendChild(spinner('searching...'));
	try {
		const res = await fetch(`/api/search?q=${encodeURIComponent(q)}&limit=15&sharedlist_id=${sharedlistId}`);
		list.innerHTML = ''; // the spinner
		if (res.status === 401) { handleUnauthorized(res); return; }
		if (res.status === 409) { hint.textContent = 'connect spotify on the home page to search.'; return; }
		if (!res.ok) { hint.textContent = 'search failed, try again.'; return; }
		const data = await res.json();
		const items = data.items || [];
		hint.textContent = items.length ? `results from ${SERVICE_NAMES[data.service] || data.service}` : 'no results.';
		items.forEach(t => list.appendChild(renderSearchResult(sharedlistId, t)));
	} catch (err) {
		console.error('Error searching:', err);
		list.innerHTML = '';
		hint.textContent = 'search failed, try again.';
	}
}

function renderSearchResult(sharedlistId, t) {
	const li = document.createElement('li');
	li.className = 'search_result';
	if (t.image_url) {
		const img = document.createElement('img');
		img.className = 'result_art';
		img.src = t.image_url;
		img.alt = '';
		li.appendChild(img);
	}
	const text = document.createElement('div');
	text.className = 'result_text';
	const name = document.createElement('div');
	name.className = 'result_name';
	name.textContent = t.name;
	const sub = document.createElement('div');
	sub.className = 'result_sub';
	sub.textContent = [t.artists, t.album].filter(Boolean).join(' · ');
	text.append(name, sub);
	li.appendChild(text);

	const btn = document.createElement('button');
	btn.className = 'result_add';
	if (t.in_list) {
		btn.textContent = 'in list';
		btn.disabled = true;
	} else {
		btn.textContent = currentRole === 'owner' ? 'add' : 'suggest';
		// with apple music set up, choose its version first; otherwise add straight away
		btn.addEventListener('click', () => appleAvailable() ? openAddPanel(sharedlistId, t, btn) : addTrack(sharedlistId, t, btn));
	}
	li.appendChild(btn);

	// clicking the result itself (not add / links) plays it, the same as a tracklist row
	if (t.spotify_id) {
		li.classList.add('playable');
		li.title = 'play';
		li.addEventListener('click', e => {
			if (e.target.closest('button, a')) return;
			playSearchResult(t, li);
		});
	}
	return li;
}

function playSearchResult(t, li) {
	if (playbackMode === 'apple') {
		// search results come from spotify; their apple version is only known once added
		document.getElementById('selected').textContent = 'search plays through spotify for now. add the track to play it with apple music.';
		return;
	}
	document.querySelectorAll('.search_result.playing').forEach(r => r.classList.remove('playing'));
	li.classList.add('playing');
	// it isn't a row of the list, so nothing in the table is "current"
	document.querySelectorAll('.tracklist tbody .row-selected').forEach(r => r.classList.remove('row-selected'));
	const art = document.getElementById('art');
	if (art && t.image_url) { art.src = t.image_url; art.hidden = false; }
	renderMediaPlayer(t.spotify_id, t.name, t.artists, t.album, [t.spotify_id]);
}

async function submitActions(sharedlistId, actions) {
	const res = await fetch(`/api/sharedlist/${sharedlistId}/actions`, {
		method: 'POST',
		headers: { 'Content-Type': 'application/json' },
		body: JSON.stringify({ actions })
	});
	if (res.status === 401) { handleUnauthorized(res); return null; }
	const data = await res.json().catch(() => ({}));
	return { status: res.status, data };
}

// returns 'added', 'suggested', or null when it didn't go through
async function addTrack(sharedlistId, track, btn) {
	const hint = document.getElementById('search_hint');
	btn.disabled = true;
	try {
		const r = await submitActions(sharedlistId, [{ kind: 'add_track', track_id: track.id }]);
		if (!r) return null;
		if (r.status === 202) {
			btn.textContent = 'suggested';
			hint.textContent = `suggested "${track.name}". the owner will approve or reject it under changes.`;
			loadSuggestions(sharedlistId);
			return 'suggested';
		}
		const result = (r.data.results || [])[0];
		if (r.status === 200 && result && result.status === 'applied') {
			btn.textContent = 'added';
			hint.textContent = `added "${track.name}" to the end of the list.`;
			if (reloadTracklist) reloadTracklist();
			loadActivity(sharedlistId);
			loadSharedlistInfo(sharedlistId);
			return 'added';
		}
		btn.disabled = false;
		hint.textContent = (result && result.reason) || r.data.error || 'could not add that track.';
	} catch (err) {
		console.error('Error adding track:', err);
		btn.disabled = false;
		hint.textContent = 'could not add that track.';
	}
	return null;
}

// --- add panel: pick the apple music version before adding ---
// sits in the player beside the art and track details. lists the closest match (selected) plus
// up to two alternatives and "none of these"; confirming adds/suggests the track and saves the
// chosen version. we can grow this later (more services, previews, ...).
let addPanelRequest = 0; // ignore answers for a panel that's since been replaced

function closeAddPanel() {
	addPanelRequest++;
	const panel = document.getElementById('add_panel');
	if (panel) panel.hidden = true;
}

async function openAddPanel(sharedlistId, track, btn) {
	const panel = document.getElementById('add_panel');
	if (!panel) return addTrack(sharedlistId, track, btn);
	const request = ++addPanelRequest;
	const verb = currentRole === 'owner' ? 'add' : 'suggest';
	const status = document.getElementById('add_panel_status');
	const list = document.getElementById('add_choices');
	const confirmBtn = document.getElementById('add_confirm');
	document.getElementById('add_panel_title').textContent = `${verb} "${track.name}" \u00b7 ${track.artists}`;
	confirmBtn.textContent = verb;
	confirmBtn.disabled = false;
	status.textContent = '';
	status.appendChild(spinner('finding it on apple music...'));
	list.innerHTML = '';
	panel.hidden = false;
	panel.scrollIntoView({ block: 'nearest', behavior: 'smooth' }); // phones: the panel is above the search box

	const choice = (value, labelText, tag, url, checked) => {
		const li = document.createElement('li');
		const label = document.createElement('label');
		const radio = document.createElement('input');
		radio.type = 'radio';
		radio.name = 'apple_choice';
		radio.value = value;
		radio.checked = checked;
		const text = document.createElement('span');
		text.className = 'choice_text';
		text.textContent = labelText;
		label.append(radio, text);
		if (tag) {
			const t = document.createElement('span');
			t.className = 'choice_tag';
			t.textContent = tag;
			label.appendChild(t);
		}
		li.appendChild(label);
		if (url) {
			const a = document.createElement('a');
			a.href = url;
			a.target = '_blank';
			a.rel = 'noopener';
			a.className = 'choice_link';
			a.title = 'listen on apple music';
			a.textContent = '\u2197';
			li.appendChild(a);
		}
		list.appendChild(li);
	};

	let matches = [];
	try {
		const res = await fetch('/api/tracks/match', {
			method: 'POST',
			headers: { 'Content-Type': 'application/json' },
			body: JSON.stringify({ track_key: track.id })
		});
		if (res.ok) matches = (await res.json()).matches || [];
	} catch (err) {
		console.error('Error matching track:', err);
	}
	if (request !== addPanelRequest) return; // another add was opened meanwhile

	const TAGS = { saved: 'saved', isrc: 'same recording', fuzzy: 'closest' };
	status.textContent = matches.length ? '' : 'not found on apple music. you can still add it.';
	matches.forEach((m, i) => {
		const label = [m.name, m.artists].filter(Boolean).join(' \u00b7 ') + (m.album ? ` (${m.album})` : '');
		const tag = i === 0 ? TAGS[m.method] : (m.method === 'isrc' ? 'same recording' : 'alternative');
		choice(m.id, label, tag, m.url, i === 0);
	});
	choice('', 'none of these', '', '', matches.length === 0);

	confirmBtn.onclick = async () => {
		confirmBtn.disabled = true;
		const picked = list.querySelector('input[name="apple_choice"]:checked')?.value ?? '';
		const outcome = await addTrack(sharedlistId, track, btn);
		if (!outcome) { confirmBtn.disabled = false; return; }
		// the version a person confirmed (or "none") replaces whatever the server guessed
		await fetch('/api/tracks/apple_id', {
			method: 'PUT',
			headers: { 'Content-Type': 'application/json' },
			body: JSON.stringify({ track_key: track.id, apple_id: picked })
		}).catch(err => console.error('Error saving apple version:', err));
		const pickedMatch = matches.find(m => m.id === picked);
		const hint = document.getElementById('search_hint');
		if (hint) hint.textContent += pickedMatch ? ` apple music: ${pickedMatch.name || 'linked'}.` : ' no apple music version.';
		closeAddPanel();
	};
	document.getElementById('add_cancel').onclick = closeAddPanel;
}

// --- changes: pending suggestions ---

function describeAction(a) {
	const t = a.track ? `${a.track.name} · ${a.track.artists}` : (a.track_id || '');
	switch (a.kind) {
	case 'add_track': return `+ ${t}`;
	case 'remove_track': return `- ${t}`;
	case 'move_track': return `~ ${t} to #${(a.to ?? 0) + 1}`;
	case 'change_meta': return `~ ${a.field}: "${a.new}"`;
	default: return a.kind;
	}
}

async function loadSuggestions(sharedlistId) {
	const btn = document.getElementById('btn_changes');
	const list = document.getElementById('suggestion_list');
	const hint = document.getElementById('changes_hint');
	if (!btn || !list) return;
	try {
		const res = await fetch(`/api/sharedlist/${sharedlistId}/suggestions?status=pending`, { cache: 'no-store' });
		if (res.status === 401) { handleUnauthorized(res); return; }
		if (!res.ok) { hint.textContent = 'could not load changes'; return; }
		const items = (await res.json()).items || [];
		btn.textContent = items.length ? `changes (${items.length})` : 'changes';

		list.innerHTML = '';
		hint.textContent = items.length ? '' : 'no pending changes.';
		const me = currentUser ? currentUser.id : -1;
		items.forEach(s => {
			const li = document.createElement('li');
			li.className = 'suggestion';
			const head = document.createElement('div');
			head.className = 'suggestion_head';
			head.textContent = `${s.author_id === me ? 'you' : s.author} suggested`;
			const when = document.createElement('span');
			when.className = 'suggestion_when';
			when.textContent = s.created_at ? s.created_at.split(' ')[0] : '';
			head.appendChild(when);
			li.appendChild(head);
			(s.actions || []).forEach(a => {
				const line = document.createElement('div');
				line.className = 'suggestion_action';
				line.textContent = describeAction(a);
				li.appendChild(line);
			});
			const buttons = document.createElement('div');
			buttons.className = 'suggestion_buttons';
			const addButton = (label, decision) => {
				const b = document.createElement('button');
				b.textContent = label;
				b.addEventListener('click', () => decideSuggestion(sharedlistId, s.id, decision));
				buttons.appendChild(b);
			};
			if (currentRole === 'owner') {
				addButton('approve', 'approve');
				addButton('reject', 'reject');
			}
			if (s.author_id === me) addButton('withdraw', 'withdraw');
			if (buttons.children.length) li.appendChild(buttons);
			list.appendChild(li);
		});
	} catch (err) {
		console.error('Error fetching suggestions:', err);
		hint.textContent = 'could not load changes';
	}
}

// recent changes people made (sync excluded), one card per batch
async function loadActivity(sharedlistId) {
	const list = document.getElementById('activity_list');
	const hint = document.getElementById('activity_hint');
	if (!list) return;
	try {
		const res = await fetch(`/api/sharedlist/${sharedlistId}/activity?limit=60`, { cache: 'no-store' });
		if (res.status === 401) { handleUnauthorized(res); return; }
		if (!res.ok) { hint.textContent = 'could not load recent changes'; return; }
		const batches = (await res.json()).items || [];
		list.innerHTML = '';
		hint.textContent = batches.length ? '' : 'no changes yet.';
		batches.forEach(b => list.appendChild(activityCard(b, false)));
	} catch (err) {
		console.error('Error fetching activity:', err);
		hint.textContent = 'could not load recent changes';
	}
}

// one batch of changes: who, when, what. withList adds which sharedlist (the home feed spans all)
function activityCard(b, withList) {
	const me = currentUser ? currentUser.id : -1;
	const li = document.createElement('li');
	li.className = 'activity';
	const head = document.createElement('div');
	head.className = 'suggestion_head';
	const who = document.createElement('span');
	who.textContent = b.actor_id === me ? 'you' : b.actor;
	if (withList) {
		who.append(' \u00b7 ');
		const link = document.createElement('a');
		link.href = `#/sharedlist/${b.sharedlist_id}`;
		link.className = 'activity_list_link';
		link.textContent = decodeEntities(b.sharedlist_name) || 'untitled sharedlist';
		who.appendChild(link);
	}
	const when = document.createElement('span');
	when.className = 'suggestion_when';
	when.textContent = b.created_at ? b.created_at.split(' ')[0] : '';
	head.append(who, when);
	li.appendChild(head);
	(b.actions || []).forEach(a => {
		const line = document.createElement('div');
		line.className = 'suggestion_action';
		line.textContent = describeAction(a);
		li.appendChild(line);
	});
	if (b.approved_by) {
		const by = document.createElement('div');
		by.className = 'activity_approved';
		by.textContent = `suggested, approved by ${b.approved_by}`;
		li.appendChild(by);
	}
	return li;
}

// home: recent changes across all of your sharedlists, rendered like a terminal session:
// a nushell-style summary table, then each batch of changes as a rustc-style diagnostic.
// everything is built from text nodes, never innerHTML, since names and titles are user data.

const ACTIVITY_KINDS = {
	add_track:    { verb: 'added',   code: 'A', mark: '+', cls: 'add' },
	remove_track: { verb: 'removed', code: 'R', mark: '-', cls: 'remove' },
	move_track:   { verb: 'moved',   code: 'M', mark: '~', cls: 'move' },
	change_meta:  { verb: 'edited',  code: 'E', mark: '~', cls: 'edit' },
};

// a terminal "pen": appends colored spans / plain text / links to a <pre>
function terminalPen(pre) {
	const span = (cls, text) => {
		const s = document.createElement('span');
		if (cls) s.className = cls.split(' ').map(c => `t-${c}`).join(' ');
		s.textContent = text;
		pre.appendChild(s);
	};
	return {
		text: t => pre.appendChild(document.createTextNode(t)),
		span,
		link: (cls, text, href) => {
			const a = document.createElement('a');
			a.className = cls.split(' ').map(c => `t-${c}`).join(' ');
			a.href = href;
			a.textContent = text;
			pre.appendChild(a);
		},
		nl: () => pre.appendChild(document.createTextNode('\n')),
	};
}

const textWidth = s => [...String(s)].length; // code points, close enough for a monospace grid
const padTo = (s, w, right = false) => {
	const gap = ' '.repeat(Math.max(0, w - textWidth(s)));
	return right ? gap + s : s + gap;
};
const clip = (s, max) => textWidth(s) > max ? [...s].slice(0, max - 1).join('') + '…' : s;

// nushell's table: rounded box drawing, green bold header + index column, numbers right-aligned
function nuTable(pen, headers, rows, numeric) {
	const all = [headers, ...rows];
	const widths = headers.map((_, i) => Math.max(...all.map(r => textWidth(r[i]))));
	const rule = (l, m, r) => { pen.span('dim', l + widths.map(w => '─'.repeat(w + 2)).join(m) + r); pen.nl(); };
	const row = (cells, isHeader) => {
		pen.span('dim', '│');
		cells.forEach((c, i) => {
			const cls = isHeader || i === 0 ? 'head' : '';
			pen.text(' ');
			pen.span(cls, padTo(String(c), widths[i], !isHeader && numeric[i]));
			pen.text(' ');
			pen.span('dim', '│');
		});
		pen.nl();
	};
	rule('╭', '┬', '╮');
	row(headers, true);
	rule('├', '┼', '┤');
	rows.forEach(r => row(r, false));
	rule('╰', '┴', '╯');
}

// how many monospace columns fit in the terminal: lines are clipped to it, like a real terminal
function terminalColumns(pre) {
	const probe = document.createElement('span');
	probe.textContent = 'M'.repeat(20);
	probe.style.visibility = 'hidden';
	pre.appendChild(probe);
	const charWidth = probe.getBoundingClientRect().width / 20 || 7;
	probe.remove();
	const cs = getComputedStyle(pre);
	const inner = pre.clientWidth - parseFloat(cs.paddingLeft) - parseFloat(cs.paddingRight);
	return Math.max(30, Math.floor(inner / charWidth));
}

function renderActivityTerminal(pre, batches, elapsedMs) {
	pre.innerHTML = '';
	const pen = terminalPen(pre);
	const me = currentUser ? currentUser.id : -1;
	pen.span('prompt', '〉'); pen.text(' ');
	const cols = terminalColumns(pre);
	const narrow = cols < 76; // the full summary table needs ~76 columns
	pen.span('cmd', 'activity'); pen.span('dim', narrow ? ' | first 40' : ' | where source != sync | first 40'); pen.nl();

	if (!batches.length) {
		pen.span('warn bold', 'warning'); pen.span('bold', ': you have no recent activity'); pen.nl();
		pen.span('gutter', '  = '); pen.span('help bold', 'help');
		pen.text(clip(': open a sharedlist and add a track to get started', cols - 8)); pen.nl();
		return;
	}

	// summary: one row per sharedlist, newest first (the order batches arrive in)
	const lists = new Map();
	for (const b of batches) {
		const name = decodeEntities(b.sharedlist_name) || 'untitled sharedlist';
		if (!lists.has(b.sharedlist_id)) lists.set(b.sharedlist_id, { name, add: 0, remove: 0, move: 0, edit: 0, last: b.created_at || '' });
		const l = lists.get(b.sharedlist_id);
		for (const a of b.actions || []) {
			const k = ACTIVITY_KINDS[a.kind];
			if (k) l[k.cls]++;
		}
	}
	// phones get the compact columns so the table fits without scrolling sideways
	if (narrow) {
		// the compact table is 28 columns of borders and numbers; the name gets the rest
		const nameWidth = Math.max(6, Math.min(16, cols - 28));
		const rows = [...lists.values()].map((l, i) => [i, clip(l.name, nameWidth), l.add, l.remove, l.move + l.edit, (l.last || '').slice(5, 10)]);
		nuTable(pen, ['#', 'sharedlist', '+', '-', '~', 'last'], rows, [true, false, true, true, true, false]);
	} else {
		const rows = [...lists.values()].map((l, i) => [i, clip(l.name, 28), l.add, l.remove, l.move, l.edit, (l.last || '').split(' ')[0]]);
		nuTable(pen, ['#', 'sharedlist', 'added', 'removed', 'moved', 'edited', 'last change'], rows,
			[true, false, true, true, true, true, false]);
	}
	pen.nl();

	// each batch as a diagnostic
	for (const b of batches) {
		const actions = b.actions || [];
		const kinds = new Set(actions.map(a => a.kind));
		const k = kinds.size === 1 ? ACTIVITY_KINDS[[...kinds][0]] : { verb: 'changed', code: 'C', cls: 'edit' };
		if (!k) continue;
		const n = actions.length;
		const what = actions.every(a => a.kind === 'change_meta') ? (n === 1 ? 'detail' : 'details') : (n === 1 ? 'track' : 'tracks');
		const code = `${k.verb}[${k.code}${String(b.batch_id).padStart(4, '0')}]`;
		const lead = `: ${n} ${what} in `;
		const name = clip(decodeEntities(b.sharedlist_name) || 'untitled sharedlist', Math.max(8, Math.min(40, cols - textWidth(code + lead) - 2)));
		pen.span(`${k.cls} bold`, code);
		pen.span('bold', lead);
		pen.link('bold listname', `\`${name}\``, `#/sharedlist/${b.sharedlist_id}`);
		pen.nl();

		const lineNo = a => a.kind === 'move_track' ? (a.to ?? 0) + 1 : (a.position ?? -1) >= 0 ? a.position + 1 : '';
		const gutterW = Math.max(1, ...actions.map(a => textWidth(lineNo(a))));
		const blank = ' '.repeat(gutterW);
		const who = b.actor_id === me ? 'you' : b.actor;
		const when = cols < 50 ? (b.created_at || '').slice(5, 16) : (b.created_at || '');
		pen.span('gutter', `${blank}--> `); pen.text(clip(`${who} · ${when}`, cols - gutterW - 4)); pen.nl();
		pen.span('gutter', `${blank} |`); pen.nl();
		for (const a of actions) {
			const ak = ACTIVITY_KINDS[a.kind] || k;
			const label = clip(a.kind === 'change_meta'
				? `${a.field}: "${a.new}"`
				: (a.track ? `${a.track.name} · ${a.track.artists}` : (a.track_id || '')), Math.min(64, cols - gutterW - 5 - (a.kind === 'move_track' ? 9 : 0)));
			pen.span('gutter', `${padTo(String(lineNo(a)), gutterW, true)} | `);
			pen.span(ak.cls, `${ak.mark} `); pen.text(label); pen.nl();
			pen.span('gutter', `${blank} | `);
			pen.span(`${ak.cls} bold`, '  ' + '^'.repeat(Math.max(1, textWidth(label))));
			if (a.kind === 'move_track') pen.span(ak.cls, narrow ? ` from #${(a.from ?? 0) + 1}` : ` moved from #${(a.from ?? 0) + 1}`);
			pen.nl();
		}
		if (b.approved_by) {
			// the --> line already says who suggested it; phones drop the repeat
			pen.span('gutter', `${blank} = `); pen.span('bold', 'note');
			const note = narrow ? `: approved by ${b.approved_by}` : `: suggested by ${who}, approved by ${b.approved_by}`;
			pen.text(clip(note, cols - gutterW - 7)); pen.nl();
		}
		pen.nl();
	}
	const total = batches.reduce((sum, b) => sum + (b.actions || []).length, 0);
	pen.span('ok bold', '    Finished');
	const changes = `${total} ${total === 1 ? 'change' : 'changes'}`;
	const from = narrow ? '' : ` from ${lists.size} ${lists.size === 1 ? 'sharedlist' : 'sharedlists'}`;
	pen.text(` ${changes}${from} in ${(elapsedMs / 1000).toFixed(2)}s`);
	pen.nl();
}

async function loadHomeActivity() {
	const pre = document.getElementById('home_activity');
	if (!pre) return;
	pre.innerHTML = '';
	const pen = terminalPen(pre);
	pen.span('ok bold', '   Compiling'); pen.text(' activity (fetching recent changes...)'); pen.nl();
	const started = performance.now();
	try {
		const res = await fetch('/api/activity?limit=40', { cache: 'no-store' });
		if (res.status === 401) { handleUnauthorized(res); return; }
		if (!res.ok) throw new Error(`status ${res.status}`);
		const batches = (await res.json()).items || [];
		renderActivityTerminal(pre, batches, performance.now() - started);
	} catch (err) {
		console.error('Error fetching home activity:', err);
		pre.innerHTML = '';
		const p = terminalPen(pre);
		p.span('remove bold', 'error'); p.span('bold', ': could not load recent activity'); p.nl();
		p.span('gutter', '  = '); p.span('help bold', 'help'); p.text(': refresh the page to try again'); p.nl();
	}
}


async function decideSuggestion(sharedlistId, suggestionId, decision) {
	const hint = document.getElementById('changes_hint');
	if (decision === 'reject' && !confirm('reject this suggestion?')) return;
	try {
		const res = await fetch(`/api/sharedlist/${sharedlistId}/suggestions/${suggestionId}`, {
			method: 'POST',
			headers: { 'Content-Type': 'application/json' },
			body: JSON.stringify({ decision })
		});
		if (res.status === 401) { handleUnauthorized(res); return; }
		const data = await res.json().catch(() => ({}));
		let message = data.error || 'could not update that suggestion';
		if (res.ok && decision === 'approve') {
			// some actions can fail on their own (e.g. the track was added meanwhile)
			const skipped = (data.results || []).filter(r => r.status === 'rejected');
			message = skipped.length
				? `approved. skipped ${skipped.length}: ${skipped.map(r => r.reason).join(', ')}`
				: 'approved.';
			if (reloadTracklist) reloadTracklist();
			loadSharedlistInfo(sharedlistId);
			loadActivity(sharedlistId);
		} else if (res.ok) {
			message = decision === 'reject' ? 'rejected.' : 'withdrawn.';
		}
		await loadSuggestions(sharedlistId); // re-renders the list, then the message goes on top
		hint.textContent = message;
	} catch (err) {
		console.error('Error deciding suggestion:', err);
		hint.textContent = 'could not update that suggestion';
	}
}

async function loadMembers(sharedlistId) {
	const list = document.getElementById('member_list');
	if (!list) return;
	try {
		const res = await fetch(`/api/sharedlist/${sharedlistId}/members`, { cache: 'no-store' });
		if (res.status === 401) { handleUnauthorized(res); return; }
		if (!res.ok) { list.textContent = 'could not load members'; return; }
		const members = (await res.json()).members || [];
		const me = currentUser ? currentUser.id : -1;
		const amOwner = members.some(m => m.user_id === me && m.role === 'owner');

		list.innerHTML = '';
		members.forEach(m => {
			const li = document.createElement('li');
			li.className = 'member';
			if (m.image_url) {
				const img = document.createElement('img');
				img.className = 'member_avatar';
				img.src = m.image_url;
				img.alt = '';
				li.appendChild(img);
			}
			const name = document.createElement('span');
			name.className = 'member_name';
			name.textContent = m.name + (m.user_id === me ? ' (you)' : '');
			li.appendChild(name);
			if (m.role === 'owner' || !amOwner) {
				const tag = document.createElement('span');
				tag.className = 'member_role';
				tag.textContent = m.role;
				li.appendChild(tag);
			} else {
				li.appendChild(roleToggle(m.role, role => changeRole(sharedlistId, m.user_id, role)));
				const btn = document.createElement('button');
				btn.className = 'member_remove';
				btn.textContent = 'remove';
				btn.addEventListener('click', () => {
					if (confirm(`remove ${m.name} from this sharedlist?`)) removeMember(sharedlistId, m.user_id, false);
				});
				li.appendChild(btn);
			}
			list.appendChild(li);
		});

		document.getElementById('invite_controls').hidden = !amOwner;
		document.getElementById('btn_leave').hidden = amOwner || !members.some(m => m.user_id === me);
	} catch (err) {
		console.error('Error fetching members:', err);
		list.textContent = 'could not load members';
	}
}

async function createInvite(sharedlistId) {
	const status = document.getElementById('invite_status');
	const input = document.getElementById('invite_link');
	status.textContent = '';
	try {
		const role = document.getElementById('invite_role').dataset.value || 'editor';
		const res = await fetch(`/api/sharedlist/${sharedlistId}/invites`, {
			method: 'POST',
			headers: { 'Content-Type': 'application/json' },
			body: JSON.stringify({ role })
		});
		if (res.status === 401) { handleUnauthorized(res); return; }
		if (!res.ok) { status.textContent = 'could not create an invite'; return; }
		const data = await res.json();
		input.value = `${location.origin}${location.pathname}#/join/${data.token}`;
		input.hidden = false;
		const expires = new Date(data.expires_at * 1000).toLocaleDateString();
		// clipboard needs a secure context; the field stays selectable either way
		try {
			await navigator.clipboard.writeText(input.value);
			status.textContent = `copied! joins as ${data.role}, expires ${expires}`;
		} catch (e) {
			input.select();
			status.textContent = `joins as ${data.role}, expires ${expires}`;
		}
	} catch (err) {
		console.error('Error creating invite:', err);
		status.textContent = 'could not create an invite';
	}
}

async function revokeInvites(sharedlistId) {
	if (!confirm('revoke every invite link for this sharedlist? people who already joined stay members.')) return;
	const status = document.getElementById('invite_status');
	try {
		const res = await fetch(`/api/sharedlist/${sharedlistId}/invites`, { method: 'DELETE' });
		if (res.status === 401) { handleUnauthorized(res); return; }
		status.textContent = res.ok ? 'all invite links revoked' : 'could not revoke invites';
		if (res.ok) {
			const input = document.getElementById('invite_link');
			input.value = '';
			input.hidden = true;
		}
	} catch (err) {
		console.error('Error revoking invites:', err);
		status.textContent = 'could not revoke invites';
	}
}

// membership changes all go through /sharedlist/<id>/members and land in the action log
async function memberRequest(sharedlistId, method, body) {
	const res = await fetch(`/api/sharedlist/${sharedlistId}/members`, {
		method,
		headers: { 'Content-Type': 'application/json' },
		body: JSON.stringify(body)
	});
	if (res.status === 401) { handleUnauthorized(res); return false; }
	if (!res.ok) {
		const data = await res.json().catch(() => ({}));
		alert(data.error || 'could not update members');
		return false;
	}
	return true;
}

async function removeMember(sharedlistId, userId, leaving) {
	try {
		if (!(await memberRequest(sharedlistId, 'DELETE', { user_id: userId }))) return;
		if (leaving) navigate('#/');
		else loadMembers(sharedlistId);
	} catch (err) {
		console.error('Error removing member:', err);
	}
}

async function changeRole(sharedlistId, userId, role) {
	try {
		await memberRequest(sharedlistId, 'PATCH', { user_id: userId, role });
	} catch (err) {
		console.error('Error changing role:', err);
	}
	loadMembers(sharedlistId); // re-sync the toggle with what the server has either way
}

async function loadMySharedlists() {
	const list = document.getElementById('my_sharedlists');
	if (!list) return;
	const empty = text => {
		list.innerHTML = '';
		const li = document.createElement('li');
		li.className = 'empty';
		li.textContent = text;
		list.appendChild(li);
	};
	try {
		const res = await fetch('/api/sharedlists', { cache: 'no-store' });
		if (res.status === 401) { handleUnauthorized(res); return; }
		if (!res.ok) { empty('could not load sharedlists'); return; }
		const items = (await res.json()).items || [];
		if (items.length === 0) { empty('none yet. pick one from playlists, or open an invite link.'); return; }

		list.innerHTML = '';
		items.forEach(s => {
			const li = document.createElement('li');
			li.className = 'my_sharedlist';
			const name = document.createElement('div');
			name.className = 'my_sharedlist_name';
			name.textContent = (s.name || 'untitled sharedlist').toLowerCase();
			const sub = document.createElement('div');
			sub.className = 'my_sharedlist_sub';
			sub.textContent = s.role === 'owner'
				? `yours · ${s.track_count} tracks`
				: `shared by ${s.owner} · ${s.role} · ${s.track_count} tracks`;
			li.append(name, sub);
			li.addEventListener('click', () => navigate(`#/sharedlist/${s.id}`));
			list.appendChild(li);
		});
	} catch (err) {
		console.error('Error fetching sharedlists:', err);
		empty('could not load sharedlists');
	}
}

async function joinSharedlist(token) {
	const box = document.getElementById('app-content');
	box.innerHTML = '<div class="join-status"><span>joining sharedlist...</span></div>';
	const say = text => { box.querySelector('.join-status span').textContent = text; };
	try {
		const res = await fetch('/api/sharedlist_join', {
			method: 'POST',
			headers: { 'Content-Type': 'application/json' },
			body: JSON.stringify({ token })
		});
		if (res.status === 401) { handleUnauthorized(res); return; }
		if (!res.ok) { say('this invite link is invalid or has expired. ask the owner for a new one.'); return; }
		const data = await res.json();
		// replace, so back doesn't land on the join link again
		location.replace(`#/sharedlist/${data.sharedlist_id}`);
	} catch (err) {
		console.error('Error joining sharedlist:', err);
		say('could not join, try again in a moment.');
	}
}

function bindControls() {
	const on = (id, ev, fn) => document.getElementById(id).addEventListener(ev, fn);
	const remote = () => playbackMode === 'remote';
	const apple = () => playbackMode === 'apple';
	// remote devices hold the queued list themselves, so next/previous go to spotify;
	// the in-page player plays one track at a time, so it steps through our rows
	// apple music, like a remote device, holds the queue itself
	on('btn_prev', 'click', () => apple() ? appleCommand(m => m.skipToPreviousItem())
		: remote() ? remoteCommand('me/player/previous', 'POST') : selectAdjacentTrack(-1));
	on('btn_next', 'click', () => apple() ? appleCommand(m => m.skipToNextItem())
		: remote() ? remoteCommand('me/player/next', 'POST') : selectAdjacentTrack(1));
	on('btn_toggle', 'click', () => {
		if (apple()) { appleCommand(m => m.playbackState === MusicKit.PlaybackStates.playing ? m.pause() : m.play()); return; }
		if (!remote()) { if (spotifyPlayer) spotifyPlayer.togglePlay(); return; }
		playbackPaused ? remoteCommand('me/player/play', 'PUT') : remoteCommand('me/player/pause', 'PUT');
	});
	on('seek', 'input', e => { seeking = true; document.getElementById('time_pos').textContent = fmtTime(+e.target.value); });
	on('seek', 'change', e => {
		seeking = false;
		if (apple()) appleCommand(m => m.seekToTime(+e.target.value / 1000));
		else if (remote()) remoteCommand(`me/player/seek?position_ms=${Math.round(+e.target.value)}`, 'PUT');
		else if (spotifyPlayer) spotifyPlayer.seek(+e.target.value);
	});
	on('volume', 'input', e => {
		if (apple()) appleCommand(m => { m.volume = +e.target.value / 100; });
		else if (remote()) remoteCommand(`me/player/volume?volume_percent=${Math.round(+e.target.value)}`, 'PUT');
		else if (spotifyPlayer) spotifyPlayer.setVolume(+e.target.value / 100);
	});
	on('btn_device', 'click', toggleDeviceMenu);
	setDeviceLabel();
	// the page was re-rendered: pull current state into the fresh DOM
	if (apple()) renderAppleState();
	else if (remote()) pollRemoteSoon();
	else if (spotifyPlayer) spotifyPlayer.getCurrentState().then(renderPlayerState);
}

async function waitForDevice(timeoutMs = 5000) {
	const start = Date.now();
	while (!spotifyDeviceId && Date.now() - start < timeoutMs) await sleep(100);
	return spotifyDeviceId;
}

function loadContent(page, box) {
	activeTimers.forEach(clearTimeout);
	activeTimers.length = 0;
	// components are fetched by JS, so a hard reload doesn't refresh them; always revalidate
	return fetch(`components/${page}.html`, { cache: 'no-cache' })
	    .then(response => {
		if (!response.ok) {
		    throw new Error('Network response was not ok');
		}
		return response.text();
	    })
	    .then(html => {
		if (box == "app") {
			document.getElementById('app-content').innerHTML = html;
		}
		else if (box == "modal") {
			const toast = document.getElementById('modal-content');
			toast.innerHTML = html;
			toast.removeAttribute('style');
			// out of the way by default: they leave on their own (any click also dismisses)
			clearTimeout(toastTimer);
			toastTimer = setTimeout(hideModal, page === 'success_modal' ? 3000 : 6000);
		}
	    })
	    .catch(error => {
		console.error('Error fetching the content:', error);
		document.getElementById('app-content').innerHTML = '<p>Error loading the page.</p>';
	    });
}

const PLAYLIST_TILE = 160; // px, every cover in the playlist picker

function fetchPlaylists() {
	return new Promise((resolve, reject) => {
		fetch('/api/playlists', { credentials: 'same-origin' })
		.then(async response => {
			if (response.status === 401) { handleUnauthorized(response); throw new Error('unauthorized'); }
			if (!response.ok) throw new Error(`the server answered ${response.status}`);
			return response.json();
		})
		.then(data => {
			resolve(data);
		})
		.catch(err => {
			reject(err);
		});
	});
}

function makeSharedlist(type, id) {
	showBusy('making your sharedlist... big playlists take a little while');
	return new Promise((resolve, reject) => {
		const body = {
			origin_type: type,
			origin_id: id
		};
		fetch('/api/sharedlist', {
			method: 'POST',
			headers: {
				'Content-Type': 'application/json'
			},
			body: JSON.stringify(body)
		})
		.then(response => {
			if (response.status === 401) { handleUnauthorized(response); throw new Error('unauthorized'); }
			return response.json();
		})
		.then(data => {
			if (data.status !== 'success') throw new Error('could not create sharedlist');
			hideBusy();
			navigate(`#/sharedlist/${data.sharedlist_id}`);
			resolve(data);
		})
		.catch(err => {
			hideBusy();
			loadContent('error_modal', 'modal');
			reject(err);
		});
	});
}

// A 401 is either "no session" (go sign in) or "signed in, but spotify isn't linked /
// its token can't be refreshed" (go to home, which has the connect button).
async function handleUnauthorized(res) {
	let body = {};
	try { body = await res.clone().json(); } catch (e) {}
	if ((body.status || body.error) === 'not signed in') {
		currentUser = null;
		showWelcome();
	} else {
		navigate('#/');
	}
}

function loadSharedlist(sharedlistId) {
	loadContent('home_sharedlist', 'app').then(async () => {
		const limit = 20;
		let loading = false;
		tracklistHasNext = true;
		currentRole = ''; // until sharedlist_info says otherwise
		// play through the user's default service: apple music in the page, or spotify
		if (playbackService() === 'apple') {
			playbackMode = 'apple';
			prepareAppleMusic().catch(() => {}); // early, so a sign-in popup can open straight from a click
		} else if (playbackMode === 'apple') {
			playbackMode = webPlaybackSupported ? 'browser' : 'remote';
		}
		bindControls();
		bindSidebar(sharedlistId);
		loadSharedlistInfo(sharedlistId);
		const tbody = document.querySelector('.tracklist tbody');
		tbody.addEventListener('click', (e) => {
			if (e.target.matches('input[type="checkbox"]')) return;

			const tr = e.target.closest('tr.tracklist_item');
			if (!tr) return;
			if (tr.classList.contains('unavailable')) {
				document.getElementById('selected').textContent =
					`${tr.querySelector('.track_title').textContent} isn't on ${SERVICE_NAMES[playbackService()]}, so it can't play here`;
				return;
			}

			tbody.querySelectorAll('.row-selected').forEach(r => r.classList.remove('row-selected'));
			tr.classList.add('row-selected');

			const trackId = rowId(tr, playbackService());
			const trackTitle = tr.querySelector('.track_title').textContent;
			const trackArtist = tr.querySelector('.track_artist').textContent;
			const trackAlbum = tr.querySelector('.track_album').textContent;
			const cachedArt = tr.dataset.image;
			const artEl = document.getElementById('art');
			if (artEl && cachedArt) { artEl.src = cachedArt; artEl.hidden = false; }
			renderMediaPlayer(trackId, trackTitle, trackArtist, trackAlbum);
		});
		const tcontainer = document.querySelector('.tracklist-scroller');
		const nearBottom = () => tcontainer.scrollHeight - tcontainer.scrollTop - tcontainer.clientHeight <= 200;
		// keep loading batches while the bottom is in reach. this runs on every scroll event
		// (cheap: the loading flag stops duplicate fetches) and again whenever a batch lands,
		// so reaching the bottom while a batch is still in flight loads the next one without
		// another scroll. every returned row is rendered, so the next offset is the row count.
		async function loadMoreIfNeeded() {
			while (!loading && tracklistHasNext && document.body.contains(tbody) && nearBottom()) {
				const before = tbody.children.length;
				if (!(await fetchBatch(before)) || tbody.children.length === before) break;
			}
		}
		tcontainer.addEventListener('scroll', () => { loadMoreIfNeeded(); });
		tbody.innerHTML = '';
		reloadTracklist = async () => {
			if (!document.body.contains(tbody)) return; // navigated away
			tbody.innerHTML = '';
			tracklistHasNext = true;
			await fetchBatch(0);
			loadMoreIfNeeded();
		};

		async function fetchBatch(offset) {
			let rowIndex = tbody.children.length + 1;
			loading = true;
			try {
				const res = await fetch(`/api/sharedlist?sharedlist_id=${sharedlistId}&offset=${offset}&limit=${limit}`);
				if (res.status === 401) { handleUnauthorized(res); return false; }
				const data = await res.json();
				if (data["items"] == null || data["items"].length == 0) {
					loading = false;
					return false;
				}
				let tracks = data["items"];
				tracks.forEach(track => {
					const tr = document.createElement('tr');
					tr.className = 'tracklist_item';
					if (track.image_url) tr.dataset.image = track.image_url;
					// no version on the service you play with: shown, but greyed out
					const service = playbackService();
					if (!(service === 'apple' ? track.apple_id : track.spotify_id)) {
						tr.classList.add('unavailable');
						tr.title = `not on ${SERVICE_NAMES[service]}`;
					}
					tr.innerHTML = `<th scope="row">${rowIndex++}</th>` +
						`<td class="song_select" style="max-width: 20px;"><input type="checkbox"></td>` +
						`<td class="track_title">${escapeHtml(track.name)}</td>` +
						`<td class="track_artist">${escapeHtml(track.artists)}</td>` +
						`<td class="track_album">${escapeHtml(track.album)}</td>` +
						`<td class="spotify_id" style="display: none;">${escapeHtml(track.spotify_id)}</td>` +
						`<td class="apple_id" style="display: none;">${escapeHtml(track.apple_id || '')}</td>`;
					tbody.appendChild(tr);
				});
				loading = false;
				tracklistHasNext = data["has_next"];
			} catch(err) {
				console.error('Error fetching tracks:', err)
				loading = false;
			}

			return true;
		}

		
		const loadingTracks = spinner('loading tracks...');
		tcontainer.prepend(loadingTracks);
		let result = await fetchBatch(0);
		if (result === false) {
			const max = 5;
			let sleep_ms = 500;
			for (let i = 0; i < max; i++) {
				await sleep(sleep_ms);
				result = await fetchBatch(0);
				if (result === true) break;
				sleep_ms *= 2;
			}
		}
		loadingTracks.remove();
		if (result === true) loadMoreIfNeeded(); // a tall window may already show the bottom
	});
}

// queue: spotify ids to hand a remote device. defaults to the selected tracklist row and the
// rows after it; search results pass just themselves.
async function renderMediaPlayer(originId, trackTitle, trackArtist, trackAlbum, queue = null) {
	const title = document.getElementById("selected");
	title.textContent = `${trackTitle} - ${trackArtist}`;

	if (playbackMode === 'apple') {
		document.getElementById('meta_title').textContent = trackTitle;
		document.getElementById('meta_artist').textContent = trackArtist;
		document.getElementById('meta_album').textContent = trackAlbum;
		const row = document.querySelector('.tracklist tbody .row-selected');
		await applePlay(queue || (row ? queueFromRow(row, 'apple') : [originId]));
		return;
	}
	if (playbackMode === 'remote') {
		document.getElementById('meta_title').textContent = trackTitle;
		document.getElementById('meta_artist').textContent = trackArtist;
		document.getElementById('meta_album').textContent = trackAlbum;
		const row = document.querySelector('.tracklist tbody .row-selected');
		await remotePlay(queue || (row ? queueFromRow(row) : [originId]));
		return;
	}

	initSpotifyPlayer();
	if (!spotifyPlayer) {
		title.textContent = 'connect spotify to play tracks';
		return;
	}
	// browsers block audio until a user gesture; this runs inside the row click
	spotifyPlayer.activateElement();

	const deviceId = await waitForDevice();
	const token = await fetchSpotifyToken();
	if (!deviceId || !token) {
		title.textContent = 'player is not ready, try again in a moment';
		return;
	}
	const res = await fetch(`https://api.spotify.com/v1/me/player/play?device_id=${encodeURIComponent(deviceId)}`, {
		method: 'PUT',
		headers: { 'Authorization': `Bearer ${token}`, 'Content-Type': 'application/json' },
		body: JSON.stringify({ uris: [`spotify:track:${originId}`] })
	});
	if (!res.ok && res.status !== 204) {
		console.error('play failed', res.status, await res.text());
		title.textContent = `${trackTitle} - could not start playback`;
	}
}

function signIn(username, password) {
	return new Promise((resolve, reject) => {
		const user = {
			username: username,
			password: password
		};
		fetch('/api/signin', {
			method: 'POST',
			headers: {
				'Content-Type': 'application/json'
			},
			body: JSON.stringify(user)
		})
		.then(response => response.json())
		.then(data => {
			if (data.status == 'success') {
				resolve(data);
			} else {
				reject(data);
			}
		})
		.catch(err => {
			reject(err);
		});
	});
}

function signUp(username, password) {
	return fetch('/api/signup', {
		method: 'POST',
		headers: { 'Content-Type': 'application/json' },
		body: JSON.stringify({ username: username, password: password })
	})
	.then(response => response.json())
	.then(data => {
		if (data.status !== 'success') throw data;
		return signIn(username, password);
	});
}

let toastTimer = null;
function hideModal() {
	clearTimeout(toastTimer);
	document.getElementById('modal-content').style.display = 'none';
}

function spotifyAuthLaunch() {
	window.location.href = "/api/spotify_signin";
}

function spawnSignUpIn(page) {
	fetch(`/components/${page}.html`, { cache: 'no-cache' })
		.then(response => {
			if (!response.ok) {
				throw new Error('Network response was not ok');
			}
			return response.text();
		})
		.then(html => {
			document.getElementById('app-content').innerHTML = html;
			if (page == 'signup') {
				document.getElementById('signupform').addEventListener('submit', function(e) {
					e.preventDefault();
					var username = document.getElementById('username').value;
					var password = document.getElementById('password').value;
					signUp(username, password)
					.then(data => afterSignIn())
					.catch(err => {
						loadContent('error_modal', 'modal');
					});
				});
			}
			if (page == "signin") {
				document.getElementById('signinform').addEventListener('submit', function(e) {
					e.preventDefault();
					var username = document.getElementById('username').value;
					var password = document.getElementById('password').value;
					signIn(username, password)
					.then(data => afterSignIn())
					.catch(err => {
						loadContent('error_modal', 'modal');
					});
				});
			}
		});	
}

function loadAuthd() {
	// the request starts right away, but the page has to exist before either outcome touches it
	// (a fast failure used to land before the markup and leave the spinner up for good)
	const pageReady = loadContent('home_auth', 'app').then(() => {
		const images = document.getElementById('lists-images');
		if (images && !images.children.length) images.appendChild(spinner('loading your playlists...'));
	});
	if (!localStorage.getItem('hint_sharedlist_seen')) {
		activeTimers.push(setTimeout(() => {
			localStorage.setItem('hint_sharedlist_seen', '1');
			loadContent('hint_sharedlist_modal', 'modal');
		}, 8000));
	}
	Promise.all([fetchPlaylists(), pageReady])
		.then(([data]) => {
			const lists = document.getElementById('lists');
			const images = document.getElementById('lists-images');
			images.querySelector('.spinner')?.remove();
			lists.style.overflowY = "scroll"
			images.style.overflowY = "scroll";
			data.items.forEach(row => {
				if (!lists) {
					console.error(`Parent container '${parentId}' not found`);
					return;
				}
				const child = document.createElement('li');
				child.textContent = row.name.toLowerCase();
				// which service it comes from (several can be linked)
				const tag = document.createElement('span');
				tag.className = 'playlist_service';
				tag.textContent = SERVICE_NAMES[row.service] || row.service;
				child.appendChild(tag);
				child.style.transition = ".2s ease";
				child.style.cursor = "pointer";
				// the server only sends your own playlists with square covers (see pickable());
				// every tile is drawn at the same size whatever the cover's real resolution
				if (!row.image_url || !row.image_width || row.image_width !== row.image_height) return;
				const img = { url: row.image_url, width: PLAYLIST_TILE * 4, height: PLAYLIST_TILE * 4 };
				const image = document.createElement('div');
				image.style.width = img.width/4 + "px";
				image.style.height = img.height/4 + "px";
				image.style.position = "relative";
				image.style.margin = "8px";
				image.style.border = "2px solid";
				image.style.display = "inline-block";
				image.style.backgroundImage = "url('" + img.url + "')";
				image.style.backgroundSize = "cover";
				image.style.transition = ".5s ease";
				image.style.cursor = "pointer";
				image.addEventListener('mouseover', function() {
					image.style.border = "3px solid white";
					image.style.width = img.width/3.9 + "px";
					image.style.height = img.height/3.9 + "px";
					child.style.color = "slategray";
				});
				image.addEventListener('mouseout', function() {
					image.style.border = "2px solid";
					image.style.width = img.width/4 + "px";
					image.style.height = img.height/4 + "px";
					child.style.color = "black";
				});
				image.addEventListener('click', () => { 
					makeSharedlist(row.service, row.id) 
				});
				child.addEventListener('click', () => makeSharedlist(row.service, row.id));
				child.addEventListener('mouseover', function() {
					image.style.border = "3px solid white";
					image.style.width = img.width/3.9 + "px";
					image.style.height = img.height/3.9 + "px";
					child.style.color = "slategray";
				});
				child.addEventListener('mouseout', function() {
					image.style.border = "2px solid";
					image.style.width = img.width/4 + "px";
					image.style.height = img.height/4 + "px";
					child.style.color = "black";
				});
				images.appendChild(image);
				lists.appendChild(child);
			});
		})
		.catch(async err => {
			// never leave the spinner up: say what happened
			console.error('Error loading playlists:', err);
			await pageReady.catch(() => {});
			const images = document.getElementById('lists-images');
			if (!images || err.message === 'unauthorized') return;
			images.querySelector('.spinner')?.remove();
			const note = document.createElement('div');
			note.className = 'panel_hint';
			note.style.padding = '14px';
			note.textContent = `couldn't load your playlists (${err.message}). try again in a moment.`;
			images.appendChild(note);
		});
}



async function fetchMe() {
	try {
		const res = await fetch('/api/me', { cache: 'no-store' });
		return res.ok ? await res.json() : null;
	} catch (e) {
		return null;
	}
}

function setActiveNav(page) {
	document.querySelectorAll('.topnav a[data-page]').forEach(l => {
		l.classList.toggle('active', l.dataset.page === page);
	});
}

function showWelcome() {
	document.getElementById('signout').hidden = true;
	setActiveNav(null);
	document.getElementById('app-content').innerHTML = welcomeHtml;
	// a signed-out invitee keeps the join hash; route() picks it up after sign-in
	if (location.hash.startsWith('#/join/')) {
		const panel = document.querySelector('.welcome-panel span');
		if (panel) panel.textContent = 'you were invited to a sharedlist! sign in or sign up to join.';
	}
}

function navigate(hash) {
	if (location.hash === hash) route();
	else location.hash = hash;
}

// #/ | #/playlists | #/sharedlist/<id> | #/join/<token> | #/<any other component>
function route() {
	if (!currentUser) { showWelcome(); return; }
	document.getElementById('signout').hidden = false;

	const m = location.hash.match(/^#\/([a-z_]*)(?:\/([A-Za-z0-9]+))?$/) || [];
	const page = m[1] || 'home';
	if (page === 'join' && m[2]) {
		setActiveNav(null);
		joinSharedlist(m[2]);
	} else if (page === 'sharedlist' && /^\d+$/.test(m[2] || '')) {
		setActiveNav('playlists');
		loadSharedlist(m[2]);
	} else if (page === 'playlists') {
		setActiveNav('playlists');
		loadAuthd();
	} else {
		setActiveNav(page);
		loadContent(page, 'app').then(() => {
			const greeting = document.getElementById('greeting');
			if (greeting) greeting.textContent = `hello, ${currentUser.username}`;
			if (page === 'home') {
				renderHomeServices();
				loadMySharedlists();
				loadHomeActivity();
			}
			if (page === 'settings') loadSettings();
		});
	}
}

async function afterSignIn() {
	// a tab closed without signing out leaves the last person's apple music sign-in behind
	await forgetAppleMusicSignIn();
	currentUser = await fetchMe();
	loadContent('success_modal', 'modal');
	route();
}

async function signOut() {
	await fetch('/api/signout', { method: 'POST' }).catch(() => {});
	// the spotify device belongs to the account that just left
	if (spotifyPlayer) spotifyPlayer.disconnect();
	spotifyPlayer = null;
	spotifyDeviceId = null;
	// ...and so does this browser's apple music sign-in
	await forgetAppleMusicSignIn();
	currentUser = null;
	history.replaceState(null, '', location.pathname);
	showWelcome();
}

document.addEventListener('DOMContentLoaded', async function() {
	welcomeHtml = document.getElementById('app-content').innerHTML;
	// any click anywhere (nav included) dismisses a toast. capture phase, so it runs even when
	// the click's own handler stops it; a toast shown *by* this click arrives later and stays.
	document.addEventListener('click', () => {
		const toast = document.getElementById('modal-content');
		if (toast && toast.style.display !== 'none' && toast.innerHTML.trim()) hideModal();
	}, true);
	if (!webPlaybackSupported) document.body.classList.add('no-web-playback');

	document.querySelectorAll('.topnav a[data-page]').forEach(link => {
		link.addEventListener('click', e => {
			e.preventDefault();
			navigate(`#/${link.dataset.page}`);
		});
	});
	document.getElementById('signout').addEventListener('click', signOut);
	window.addEventListener('hashchange', route);

	// the spotify callback used to land on ?id_token=true
	if (new URLSearchParams(location.search).get('id_token') === 'true') {
		history.replaceState(null, '', `${location.pathname}#/playlists`);
	}

	currentUser = await fetchMe();
	route();
});
