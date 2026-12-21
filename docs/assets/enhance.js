/* SPDX-FileCopyrightText: 2026 Fidenne
   SPDX-License-Identifier: LicenseRef-Fidenne-Freeware */
/* Optional progressive enhancement only. The site works fully without it.
   - Light / dark toggle in the header (the page follows the OS setting otherwise).
   - Swaps themed screenshots to match a manual choice.
   - ?theme=light|dark overrides the initial theme; no network requests, no tracking. */
(function () {
  var root = document.documentElement;
  root.classList.add('js-enabled');

  var storageKey = 'fidenne-theme';

  function getSystemTheme() {
    return window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches
      ? 'dark'
      : 'light';
  }

  function applyTheme(mode) {
    if (mode === 'light' || mode === 'dark') {
      root.setAttribute('data-theme', mode);
    } else {
      root.removeAttribute('data-theme');
    }

    var effective = mode === 'light' || mode === 'dark' ? mode : getSystemTheme();

    // Update themed <picture> elements so manual toggle shows the matching dark/light screenshot
    var pictures = document.querySelectorAll('picture[data-themed="true"]');
    pictures.forEach(function (pic) {
      var source = pic.querySelector('source[data-dark-src]');
      var img = pic.querySelector('img[data-light-src]');
      if (!source || !img) return;
      if (mode === 'dark') {
        source.setAttribute('media', 'all');
        img.src = source.getAttribute('data-dark-src');
      } else if (mode === 'light') {
        source.setAttribute('media', 'not all');
        img.src = img.getAttribute('data-light-src');
      } else {
        source.setAttribute('media', '(prefers-color-scheme: dark)');
        img.src = img.getAttribute('data-light-src');
      }
    });

    var btn = document.getElementById('theme-toggle');
    if (btn) {
      var labelDark = btn.getAttribute('data-label-dark') || 'Dark';
      var labelLight = btn.getAttribute('data-label-light') || 'Light';
      var labelTarget = effective === 'dark' ? labelLight : labelDark;
      btn.setAttribute('aria-pressed', effective === 'dark' ? 'true' : 'false');
      var textEl = btn.querySelector('.theme-toggle-text');
      if (textEl) textEl.textContent = labelTarget;
    }
  }

  // Support URL query (?theme=dark or ?theme=light) for shared links
  var urlTheme = null;
  try { urlTheme = new URLSearchParams(window.location.search).get('theme'); } catch (e) {}
  var saved = null;
  try {
    saved = sessionStorage.getItem(storageKey);
  } catch (e) {}

  var initial = (urlTheme === 'dark' || urlTheme === 'light') ? urlTheme : saved;
  applyTheme(initial);

  var btn = document.getElementById('theme-toggle');
  if (btn) {
    btn.addEventListener('click', function () {
      var current = root.getAttribute('data-theme') || getSystemTheme();
      var next = current === 'dark' ? 'light' : 'dark';
      try {
        sessionStorage.setItem(storageKey, next);
      } catch (e) {}
      applyTheme(next);
    });
  }
  // Open a closed <details> topic when the page is opened or jumped to via its #id.
  function openTarget() {
    var id;
    try { id = decodeURIComponent(window.location.hash.slice(1)); } catch (e) { return; }
    var el = id && document.getElementById(id);
    if (el && el.classList.contains('moved')) window.location.replace(el.href);
    if (el && el.tagName === 'DETAILS') el.open = true;
  }
  openTarget();
  window.addEventListener('hashchange', openTarget);
  // A second visit to the same fragment does not fire hashchange after manual collapse.
  document.querySelectorAll('a[href^="#"]').forEach(function (link) {
    link.addEventListener('click', function () {
      if (link.hash && link.hash === window.location.hash) openTarget();
    });
  });
})();
