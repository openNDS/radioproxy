(function () {
  'use strict';

  var audio = document.getElementById('rp-audio');
  var playBtn = document.getElementById('playBtn');
  var volEl = document.getElementById('volume');
  var tabsEl = document.getElementById('stream-tabs');
  var bannerImg = document.getElementById('banner');
  var titleEl = document.getElementById('ui-title');
  var kickerEl = document.getElementById('ui-kicker');
  var onairDot = document.getElementById('onair');
  var loglineStateEl = document.getElementById('logline-state');
  var loglineStationEl = document.getElementById('logline-station');
  var loglineMetaEl = document.getElementById('logline-meta');
  var stationNameEl = document.getElementById('station-name');
  var playerTitleEl = document.getElementById('player-title');
  var loadingEl = document.getElementById('stream-loading');
  var statusEl = document.getElementById('status');
  var errorEl = document.getElementById('stream-error');
  var northStatusEl = document.getElementById('north-status');
  var trackEl = document.getElementById('track');
  var clockLabelEl = document.getElementById('clock-label');
  var clockEl = document.getElementById('digiclk');
  var m3uCurrent = document.getElementById('m3u-current');
  var m3uAll = document.getElementById('m3u-all');
  var footByEl = document.getElementById('foot-by');
  var versionEl = document.getElementById('version');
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

  // Volume: default 1.0 (100%) matching radioplayer v2.0.2
  var savedVol = null;
  try { savedVol = localStorage.getItem('rp_vol'); } catch (e) {}
  var initVol = (savedVol !== null && !isNaN(parseFloat(savedVol))) ? parseFloat(savedVol) : 1.0;
  initVol = Math.max(0, Math.min(1, initVol));
  volEl.value = String(initVol);
  audio.volume = initVol;

  volEl.addEventListener('input', function () {
    var v = parseFloat(volEl.value);
    if (isNaN(v)) v = 1.0;
    audio.volume = v;
    try { localStorage.setItem('rp_vol', String(v)); } catch (e) {}
  });

  // Playlists dropdown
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

  function currentStreamObj() {
    for (var i = 0; i < state.streams.length; i++) {
      if (state.streams[i].id === state.current) return state.streams[i];
    }
    return state.streams[0] || null;
  }

  function updateBeacon(s) {
    onairDot.classList.remove('is-live', 'is-fallback');
    if (state.playing) {
      if (s && s.source === 'fallback') {
        onairDot.classList.add('is-fallback');
        loglineStateEl.textContent = 'RELAY';
      } else {
        onairDot.classList.add('is-live');
        loglineStateEl.textContent = 'ON AIR';
      }
    } else {
      loglineStateEl.textContent = 'STANDBY';
    }
  }

  function setPlayingUi(on) {
    state.playing = on;
    playBtn.classList.toggle('is-playing', on);
    playBtn.setAttribute('aria-pressed', on ? 'true' : 'false');
    playBtn.setAttribute('aria-label', on ? 'Pause' : 'Play');
    if (on) {
      loadingEl.hidden = true;
      statusEl.hidden = true;
      errorEl.hidden = true;
    }
    updateBeacon(currentStreamObj());
  }

  function updateStationUi(s) {
    if (!s) return;
    var tabLabel = (s.tab || s.id).toUpperCase();
    loglineStationEl.textContent = tabLabel;

    var meta = [];
    if (s.bitrate) meta.push(s.bitrate + ' kbps');
    if (s.content_type && s.content_type.indexOf('aac') >= 0) meta.push('AAC');
    else meta.push('MP3');
    loglineMetaEl.textContent = ' · ' + meta.join(' ');

    stationNameEl.textContent = s.name || s.id;
    var subtitle = (s.name || s.id) + ' Player';
    if (typeof s.listeners === 'number' && s.listeners > 0) {
      subtitle += ' · ' + s.listeners + (s.listeners === 1 ? ' listener' : ' listeners');
    }
    playerTitleEl.textContent = subtitle;

    trackEl.textContent = s.title || 'No track information available';

    if (s.source === 'fallback') {
      northStatusEl.textContent = 'Primary feed off-air — now relaying ' +
        (s.source_label || 'fallback stream') + '.';
    } else {
      northStatusEl.textContent = '';
    }

    var bannerUrl = s.banner || '/img/mvcaroline.webp';
    if (bannerImg.getAttribute('data-src') !== bannerUrl) {
      bannerImg.setAttribute('data-src', bannerUrl);
      bannerImg.src = bannerUrl;
      bannerImg.alt = (s.name || s.id) + ' banner';
    }

    m3uCurrent.href = '/' + encodeURIComponent(s.id) + '.m3u';
    m3uCurrent.setAttribute('download', s.id + '.m3u');
    m3uCurrent.textContent = 'Download ' + (s.name || s.id) + ' (.m3u)';
    m3uAll.href = '/playlist.m3u';
    m3uAll.setAttribute('download', 'radioproxy-playlist.m3u');

    updateBeacon(s);
  }

  function renderTabs() {
    tabsEl.innerHTML = '';
    state.streams.forEach(function (s) {
      var a = document.createElement('a');
      a.href = '?stream=' + encodeURIComponent(s.id);
      a.textContent = s.tab || s.id;
      a.title = s.name || s.id;
      if (s.id === state.current) a.setAttribute('aria-current', 'page');
      a.addEventListener('click', function (ev) {
        ev.preventDefault();
        selectStream(s.id, state.playing);
      });
      tabsEl.appendChild(a);
    });
  }

  function startStream(id) {
    state.userPaused = false;
    state.lastAdvance = 0;
    state.lastAdvanceWall = Date.now();
    statusEl.hidden = true;
    errorEl.hidden = true;
    loadingEl.hidden = false;
    loglineStateEl.textContent = 'TUNING';
    audio.pause();
    audio.src = '/stream/' + encodeURIComponent(id) + '?_t=' + Date.now();
    audio.load();
    audio.play().then(function () {
      setPlayingUi(true);
    }).catch(function () {
      loadingEl.hidden = true;
      setPlayingUi(false);
    });
  }

  function stopStream() {
    state.userPaused = true;
    audio.pause();
    audio.removeAttribute('src');
    audio.load();
    loadingEl.hidden = true;
    statusEl.hidden = true;
    setPlayingUi(false);
  }

  function selectStream(id, autoPlay) {
    state.current = id;
    try { history.replaceState(null, '', '?stream=' + encodeURIComponent(id)); } catch (e) {}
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
      loadingEl.hidden = true;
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
      loadingEl.hidden = true;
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

  // Clock: "UK time" when Europe/London, else configured tz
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

  function setTitle(rawTitle) {
    if (!rawTitle) return;
    document.title = rawTitle;
    var m = rawTitle.match(/^(.*)\s+(Player)$/i);
    if (m) {
      titleEl.innerHTML = '';
      titleEl.appendChild(document.createTextNode(m[1] + ' '));
      var em = document.createElement('em');
      em.textContent = m[2];
      titleEl.appendChild(em);
    } else {
      titleEl.textContent = rawTitle;
    }
  }

  // Poll /status every 5 s
  function pollStatus() {
    fetch('/status', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (data) {
        var ui = data.ui || {};
        var rp = data.radioproxy || {};
        if (ui.title) setTitle(ui.title);
        if (ui.kicker) kickerEl.textContent = ui.kicker;
        if (ui.clock_tz) state.tz = ui.clock_tz;
        if (ui.footer) footByEl.textContent = ui.footer;
        if (rp.version) {
          versionEl.textContent = 'radioproxy ' + rp.version +
            (rp.build_commit ? ' (' + rp.build_commit + ')' : '');
        }
        state.streams = Array.isArray(data.streams) ? data.streams : [];
        if (!state.current && state.streams.length > 0) {
          var qStream = new URLSearchParams(location.search).get('stream') || '';
          var hashId = (location.hash || '').replace(/^#/, '');
          var pick = qStream || hashId;
          var foundPick = pick && state.streams.some(function (s) { return s.id === pick; });
          var foundDef = ui.default_stream && state.streams.some(function (s) { return s.id === ui.default_stream; });
          state.current = foundPick ? pick : (foundDef ? ui.default_stream : state.streams[0].id);
        }
        renderTabs();
        updateStationUi(currentStreamObj());
      })
      .catch(function () {});
  }
  pollStatus();
  setInterval(pollStatus, 5000);
})();
