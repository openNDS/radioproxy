(function () {
  'use strict';

  var audio = document.getElementById('rp-audio');
  var playBtn = document.getElementById('playBtn');
  var muteBtn = document.getElementById('muteBtn');
  var volEl = document.getElementById('vol');
  var tabsEl = document.getElementById('stream-tabs');
  var bannerImg = document.getElementById('banner-img');
  var titleEl = document.getElementById('ui-title');
  var eyebrowEl = document.getElementById('ui-eyebrow');
  var onairDot = document.getElementById('onair-dot');
  var stationNameEl = document.getElementById('station-name');
  var streamMetaEl = document.getElementById('stream-meta');
  var deckStateEl = document.getElementById('deck-state');
  var statusEl = document.getElementById('status');
  var fallbackEl = document.getElementById('fallback-note');
  var trackEl = document.getElementById('track');
  var clockLabelEl = document.getElementById('clock-label');
  var clockEl = document.getElementById('digiclk');
  var m3uCurrent = document.getElementById('m3u-current');
  var m3uAll = document.getElementById('m3u-all');
  var metaRightEl = document.getElementById('meta-right');
  var playlistBtn = document.getElementById('playlist-btn');
  var playlistDropdown = document.getElementById('playlist-dropdown');

  var state = {
    streams: [],
    current: null,
    playing: false,
    userPaused: false,
    tz: 'Europe/London',
    lastAdvance: 0,
    lastAdvanceWall: Date.now()
  };

  // Volume: default to 1.0 (100%) matching radioplayer v2.0.2
  var savedVol = null;
  try { savedVol = localStorage.getItem('rp_vol'); } catch (e) {}
  var initVol = (savedVol !== null && !isNaN(parseFloat(savedVol))) ? parseFloat(savedVol) : 1.0;
  initVol = Math.max(0, Math.min(1, initVol));
  volEl.value = String(initVol);
  audio.volume = initVol;

  function updateMuteUi() {
    var muted = audio.muted || audio.volume === 0;
    muteBtn.setAttribute('aria-pressed', muted ? 'true' : 'false');
    muteBtn.setAttribute('aria-label', muted ? 'Unmute' : 'Mute');
  }
  updateMuteUi();

  volEl.addEventListener('input', function () {
    var v = parseFloat(volEl.value);
    if (isNaN(v)) v = 1.0;
    audio.volume = v;
    if (v > 0 && audio.muted) audio.muted = false;
    try { localStorage.setItem('rp_vol', String(v)); } catch (e) {}
    updateMuteUi();
  });

  muteBtn.addEventListener('click', function () {
    audio.muted = !audio.muted;
    updateMuteUi();
  });

  // Playlists dropdown toggle
  function closeMenu() {
    playlistDropdown.hidden = true;
    playlistBtn.setAttribute('aria-expanded', 'false');
  }
  playlistBtn.addEventListener('click', function (ev) {
    ev.stopPropagation();
    var open = !playlistDropdown.hidden;
    playlistDropdown.hidden = open;
    playlistBtn.setAttribute('aria-expanded', open ? 'false' : 'true');
  });
  playlistDropdown.addEventListener('click', function () {
    closeMenu();
  });
  document.addEventListener('click', function (ev) {
    if (!playlistDropdown.hidden && !ev.target.closest('#playlist-menu')) {
      closeMenu();
    }
  });
  document.addEventListener('keydown', function (ev) {
    if (ev.key === 'Escape' && !playlistDropdown.hidden) {
      closeMenu();
      playlistBtn.focus();
    }
  });

  function setPlayingUi(on) {
    state.playing = on;
    playBtn.setAttribute('aria-pressed', on ? 'true' : 'false');
    playBtn.setAttribute('aria-label', on ? 'Stop' : 'Play');
    onairDot.classList.toggle('live', on);
    if (on) {
      statusEl.hidden = true;
      deckStateEl.textContent = 'Live stream playing';
    } else {
      deckStateEl.textContent = 'Press play to listen';
    }
  }

  function currentStreamObj() {
    for (var i = 0; i < state.streams.length; i++) {
      if (state.streams[i].id === state.current) return state.streams[i];
    }
    return state.streams[0] || null;
  }

  function updateStationUi(s) {
    if (!s) return;
    stationNameEl.textContent = s.name || s.id;
    var parts = [];
    if (s.bitrate) parts.push(s.bitrate + ' kbps');
    if (s.content_type && s.content_type.indexOf('aac') >= 0) parts.push('AAC');
    else parts.push('MP3');
    if (typeof s.listeners === 'number') {
      parts.push(s.listeners + (s.listeners === 1 ? ' listener' : ' listeners'));
    }
    streamMetaEl.textContent = parts.join(' · ');

    trackEl.textContent = s.title || 'Live broadcast';

    if (s.source === 'fallback') {
      fallbackEl.textContent = 'Primary feed off-air — now relaying ' +
        (s.source_label || 'fallback stream');
      fallbackEl.hidden = false;
    } else {
      fallbackEl.hidden = true;
    }

    var bannerUrl = s.banner || '/assets/placeholder.svg';
    if (bannerImg.getAttribute('data-src') !== bannerUrl) {
      bannerImg.setAttribute('data-src', bannerUrl);
      bannerImg.src = bannerUrl;
      bannerImg.alt = (s.name || s.id) + ' banner';
      if (s.banner) {
        document.documentElement.style.setProperty('--bg-banner', 'url("' + bannerUrl + '")');
      } else {
        document.documentElement.style.setProperty('--bg-banner', 'none');
      }
    }

    m3uCurrent.href = '/' + encodeURIComponent(s.id) + '.m3u';
    m3uCurrent.setAttribute('download', s.id + '.m3u');
    m3uCurrent.textContent = 'Download ' + (s.name || s.id) + ' (.m3u)';
    m3uAll.href = '/playlist.m3u';
    m3uAll.setAttribute('download', 'radioproxy-playlist.m3u');
  }

  function renderTabs() {
    tabsEl.innerHTML = '';
    state.streams.forEach(function (s) {
      var btn = document.createElement('button');
      btn.type = 'button';
      btn.textContent = s.tab || s.id;
      btn.title = s.name || s.id;
      if (s.id === state.current) btn.classList.add('active');
      if (s.source === 'fallback') btn.classList.add('fallback');
      btn.addEventListener('click', function () {
        selectStream(s.id, state.playing);
      });
      tabsEl.appendChild(btn);
    });
  }

  function startStream(id) {
    state.userPaused = false;
    state.lastAdvance = 0;
    state.lastAdvanceWall = Date.now();
    statusEl.hidden = true;
    deckStateEl.textContent = 'Connecting…';
    audio.pause();
    audio.src = '/stream/' + encodeURIComponent(id) + '?_t=' + Date.now();
    audio.load();
    audio.play().then(function () {
      setPlayingUi(true);
    }).catch(function () {
      setPlayingUi(false);
    });
  }

  function stopStream() {
    state.userPaused = true;
    audio.pause();
    audio.removeAttribute('src');
    audio.load();
    statusEl.hidden = true;
    setPlayingUi(false);
  }

  function selectStream(id, autoPlay) {
    state.current = id;
    try { history.replaceState(null, '', '#' + encodeURIComponent(id)); } catch (e) {}
    renderTabs();
    updateStationUi(currentStreamObj());
    if (autoPlay) startStream(id);
  }

  playBtn.addEventListener('click', function () {
    if (state.playing) {
      stopStream();
    } else if (state.current) {
      startStream(state.current);
    }
  });

  audio.addEventListener('playing', function () {
    setPlayingUi(true);
  });
  audio.addEventListener('timeupdate', function () {
    if (audio.currentTime > state.lastAdvance + 0.1) {
      state.lastAdvance = audio.currentTime;
      state.lastAdvanceWall = Date.now();
      statusEl.hidden = true;
    }
  });
  audio.addEventListener('stalled', function () {
    if (state.playing && !state.userPaused) statusEl.hidden = false;
  });
  audio.addEventListener('waiting', function () {
    if (state.playing && !state.userPaused) statusEl.hidden = false;
  });
  audio.addEventListener('ended', function () {
    if (!state.userPaused && state.current) startStream(state.current);
  });
  audio.addEventListener('error', function () {
    if (!state.userPaused && state.playing) {
      statusEl.hidden = false;
      setTimeout(function () {
        if (!state.userPaused && state.current) startStream(state.current);
      }, 3000);
    }
  });

  // Watchdog: recover if stream stalls > 12 s while playing
  setInterval(function () {
    if (state.playing && !state.userPaused && state.current) {
      if (Date.now() - state.lastAdvanceWall > 12000) {
        statusEl.hidden = false;
        startStream(state.current);
      }
    }
  }, 4000);

  // Clock: "UK time" when Europe/London (matches radioplayer v2.0.2), else configured tz
  function formatClockLabel(tz) {
    if (!tz || tz === 'Europe/London') return 'UK time';
    return tz.replace(/^.*\//, '').replace(/_/g, ' ') + ' time';
  }
  function tickClock() {
    var now = new Date();
    try {
      clockEl.textContent = new Intl.DateTimeFormat('en-GB', {
        timeZone: state.tz || 'Europe/London',
        hour: '2-digit',
        minute: '2-digit',
        second: '2-digit',
        hour12: false
      }).format(now);
    } catch (e) {
      clockEl.textContent = now.toTimeString().slice(0, 8);
    }
    clockLabelEl.textContent = formatClockLabel(state.tz);
  }
  tickClock();
  setInterval(tickClock, 1000);

  // Poll /status every 5 s
  function pollStatus() {
    fetch('/status', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (data) {
        var ui = data.ui || {};
        var rp = data.radioproxy || {};
        if (ui.title) {
          titleEl.textContent = ui.title;
          document.title = ui.title;
        }
        if (ui.kicker) eyebrowEl.textContent = ui.kicker;
        if (ui.clock_tz) state.tz = ui.clock_tz;
        if (rp.version) {
          metaRightEl.textContent = 'radioproxy ' + rp.version +
            (rp.role ? ' (' + rp.role + ')' : '');
        }
        state.streams = Array.isArray(data.streams) ? data.streams : [];
        if (!state.current && state.streams.length > 0) {
          var hashId = (location.hash || '').replace(/^#/, '');
          var foundHash = state.streams.some(function (s) { return s.id === hashId; });
          var foundDef = ui.default_stream && state.streams.some(function (s) { return s.id === ui.default_stream; });
          state.current = foundHash ? hashId : (foundDef ? ui.default_stream : state.streams[0].id);
        }
        renderTabs();
        updateStationUi(currentStreamObj());
      })
      .catch(function () {});
  }
  pollStatus();
  setInterval(pollStatus, 5000);
})();
