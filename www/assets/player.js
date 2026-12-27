/* radioproxy embedded web player — driven entirely by /status */
(function () {
  'use strict';

  var statusData = null;
  var currentId = null;
  var wantPlaying = false;
  var reconnectTimer = null;

  var el = {
    dot: document.getElementById('onair-dot'),
    kicker: document.getElementById('kicker-text'),
    title: document.getElementById('ui-title'),
    tabs: document.getElementById('station-tabs'),
    deck: document.getElementById('deck'),
    bannerWrap: document.getElementById('banner-wrap'),
    bannerImg: document.getElementById('banner-img'),
    logline: document.getElementById('logline'),
    playBtn: document.getElementById('play-btn'),
    playIcon: document.getElementById('play-icon'),
    stationName: document.getElementById('station-name'),
    stationSub: document.getElementById('station-sub'),
    volume: document.getElementById('volume'),
    volPct: document.getElementById('vol-pct'),
    notice: document.getElementById('fallback-notice'),
    nowTitle: document.getElementById('now-title'),
    m3uLink: document.getElementById('m3u-link'),
    playlistLink: document.getElementById('playlist-link'),
    clock: document.getElementById('clock'),
    footerText: document.getElementById('footer-text'),
    audio: document.getElementById('audio')
  };

  function queryStreamParam() {
    try {
      var p = new URLSearchParams(window.location.search);
      return p.get('stream');
    } catch (e) {
      return null;
    }
  }

  function findStream(id) {
    if (!statusData || !statusData.streams) return null;
    for (var i = 0; i < statusData.streams.length; i++) {
      if (statusData.streams[i].id === id) return statusData.streams[i];
    }
    return null;
  }

  function setPlayVisual(playing) {
    el.playBtn.classList.toggle('playing', playing);
    el.playBtn.setAttribute('aria-label', playing ? 'Stop' : 'Play');
    el.playIcon.innerHTML = playing
      ? '<rect x="6" y="6" width="12" height="12" fill="currentColor"/>'
      : '<polygon points="7,5 20,12 7,19" fill="currentColor"/>';
  }

  function updateMediaSession(s) {
    if (!('mediaSession' in navigator) || !s) return;
    try {
      navigator.mediaSession.metadata = new MediaMetadata({
        title: s.title || s.name,
        artist: s.name,
        album: (statusData && statusData.ui && statusData.ui.title) || 'radioproxy'
      });
    } catch (e) {}
  }

  function renderActive() {
    var s = findStream(currentId);
    if (!s) return;

    var isFallback = s.source === 'fallback';
    var stateTag = 'TUNING';
    if (wantPlaying && !el.audio.paused) {
      if (isFallback) {
        stateTag = (s.tab || s.id).toUpperCase() + ' SILENT';
      } else if (s.fallback && s.fallback.on_air) {
        stateTag = 'ON AIR';
      } else {
        stateTag = 'LIVE';
      }
    } else if (s.state === 'playing') {
      stateTag = isFallback ? (s.tab || s.id).toUpperCase() + ' SILENT' : 'LIVE';
    }

    el.dot.className = 'dot' + (wantPlaying && !el.audio.paused ? (isFallback ? ' fallback' : ' live') : '');

    var fmt = 'MP3';
    if (s.content_type && s.content_type.indexOf('aac') !== -1) fmt = 'AAC';
    else if (s.content_type && s.content_type.indexOf('ogg') !== -1) fmt = 'OGG';
    var parts = [stateTag, (s.tab || s.name).toUpperCase()];
    if (s.bitrate > 0) parts.push(s.bitrate + ' KBPS ' + fmt);
    el.logline.textContent = parts.join(' · ');

    el.stationName.textContent = s.name;
    var subParts = [];
    subParts.push(s.listeners + (s.listeners === 1 ? ' listener' : ' listeners'));
    if (s.source === 'parent') subParts.push('via parent proxy');
    else if (s.source === 'fallback') subParts.push('fallback active');
    el.stationSub.textContent = subParts.join(' · ');

    if (s.banner) {
      el.bannerImg.src = s.banner;
      el.bannerImg.alt = s.name;
      el.bannerWrap.classList.add('visible');
      el.deck.classList.add('has-banner');
    } else {
      el.bannerWrap.classList.remove('visible');
      el.deck.classList.remove('has-banner');
    }

    if (isFallback) {
      var lvl = (s.fallback && typeof s.fallback.level_db === 'number')
        ? ' (' + s.fallback.level_db.toFixed(1) + ' dB)' : '';
      var lbl = s.source_label ? ' Playing ' + s.source_label + '.' : ' Playing fallback stream.';
      el.notice.textContent = (s.tab || s.name) + ' is off air' + lvl + '.' + lbl;
      el.notice.classList.add('visible');
    } else {
      el.notice.classList.remove('visible');
    }

    el.nowTitle.textContent = s.title || (wantPlaying ? 'Live broadcast' : 'Press play to tune in');
    el.m3uLink.href = '/' + encodeURIComponent(s.id) + '.m3u';
    el.m3uLink.textContent = s.id + '.m3u';
    updateMediaSession(s);
  }

  function renderTabs() {
    el.tabs.innerHTML = '';
    if (!statusData || !statusData.streams) return;
    statusData.streams.forEach(function (s) {
      var b = document.createElement('button');
      b.type = 'button';
      b.className = 'tab-btn' + (s.id === currentId ? ' active' : '');
      b.textContent = s.tab || s.name;
      b.addEventListener('click', function () { selectStream(s.id, true); });
      el.tabs.appendChild(b);
    });
  }

  function startAudio() {
    if (!currentId) return;
    clearTimeout(reconnectTimer);
    el.audio.src = '/stream/' + encodeURIComponent(currentId);
    el.audio.load();
    var p = el.audio.play();
    if (p && p.catch) {
      p.catch(function () {
        setPlayVisual(false);
        wantPlaying = false;
      });
    }
    setPlayVisual(true);
    renderActive();
  }

  function stopAudio() {
    wantPlaying = false;
    clearTimeout(reconnectTimer);
    el.audio.pause();
    el.audio.removeAttribute('src');
    el.audio.load();
    setPlayVisual(false);
    renderActive();
  }

  function selectStream(id, autoPlay) {
    currentId = id;
    try {
      var url = new URL(window.location.href);
      url.searchParams.set('stream', id);
      window.history.pushState({ stream: id }, '', url.toString());
    } catch (e) {}
    renderTabs();
    renderActive();
    if (autoPlay || wantPlaying) {
      wantPlaying = true;
      startAudio();
    }
  }

  function updateClock() {
    var tz = (statusData && statusData.ui && statusData.ui.clock_tz) || 'Europe/London';
    try {
      var now = new Date();
      var t = now.toLocaleTimeString('en-GB', { timeZone: tz, hour: '2-digit', minute: '2-digit', second: '2-digit' });
      el.clock.textContent = t + ' ' + tz.split('/').pop().replace('_', ' ');
    } catch (e) {
      el.clock.textContent = new Date().toLocaleTimeString();
    }
  }

  function pollStatus() {
    fetch('/status', { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (d) {
        statusData = d;
        if (d.ui) {
          if (d.ui.title) {
            document.title = d.ui.title;
            el.title.textContent = d.ui.title;
          }
          if (d.ui.kicker) el.kicker.textContent = d.ui.kicker;
          if (d.ui.footer) el.footerText.textContent = d.ui.footer;
          else if (d.radioproxy) {
            el.footerText.textContent = 'radioproxy ' + d.radioproxy.version + ' (' + d.radioproxy.role + ')';
          }
        }
        if (!currentId && d.streams && d.streams.length) {
          var q = queryStreamParam();
          currentId = (q && findStream(q)) ? q : ((d.ui && d.ui.default_stream && findStream(d.ui.default_stream)) ? d.ui.default_stream : d.streams[0].id);
        }
        renderTabs();
        renderActive();
        updateClock();
      })
      .catch(function () {});
  }

  el.playBtn.addEventListener('click', function () {
    if (wantPlaying) {
      stopAudio();
    } else {
      wantPlaying = true;
      startAudio();
    }
  });

  el.volume.addEventListener('input', function () {
    var v = parseFloat(el.volume.value);
    el.audio.volume = v;
    el.volPct.textContent = Math.round(v * 100) + '%';
  });

  el.audio.addEventListener('playing', function () { renderActive(); });
  el.audio.addEventListener('error', function () {
    if (wantPlaying) {
      el.logline.textContent = 'RECONNECTING…';
      clearTimeout(reconnectTimer);
      reconnectTimer = setTimeout(startAudio, 3000);
    }
  });
  el.audio.addEventListener('ended', function () {
    if (wantPlaying) {
      clearTimeout(reconnectTimer);
      reconnectTimer = setTimeout(startAudio, 2000);
    }
  });

  window.addEventListener('popstate', function () {
    var q = queryStreamParam();
    if (q && findStream(q) && q !== currentId) {
      currentId = q;
      renderTabs();
      renderActive();
      if (wantPlaying) startAudio();
    }
  });

  el.audio.volume = parseFloat(el.volume.value);
  pollStatus();
  setInterval(pollStatus, 10000);
  setInterval(updateClock, 1000);
})();
