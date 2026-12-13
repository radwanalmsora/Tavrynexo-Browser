(function (mode) {
  const score = e => [...e.querySelectorAll(':scope > p')].reduce((n, p) => n + p.innerText.length, 0);
  const root = [...document.querySelectorAll('article,main,div,section')].reduce((a, b) => score(b) > score(a) ? b : a, document.body);
  const blocks = [...root.querySelectorAll('h1,h2,h3,p,li,blockquote,pre,img')]
    .filter(e => e.tagName === 'IMG' ? e.width > 200 : e.innerText.trim());
  if (mode === 'speak') {
    if (speechSynthesis.speaking || speechSynthesis.pending) return speechSynthesis.cancel();
    const text = String(getSelection()).trim() || blocks.map(e => e.innerText || '').join('\n').trim() || document.body.innerText;
    for (const part of text.match(/[^.!?؟\n]{1,200}[.!?؟]?/g) || []) {
      const u = new SpeechSynthesisUtterance(part);
      u.lang = /[\u0600-\u06FF]/.test(part) ? 'ar-SA' : 'en-US';
      speechSynthesis.speak(u);
    }
    return;
  }
  const old = document.getElementById('tvx-reader');
  if (old) return old.remove();
  const el = (tag, text) => { const e = document.createElement(tag); if (text) e.textContent = text; e.dir = 'auto'; return e; };
  const host = document.createElement('div');
  host.id = 'tvx-reader';
  host.style.cssText = 'position:fixed;inset:0;z-index:2147483647;overflow:auto';
  const shadow = host.attachShadow({ mode: 'open' });
  const page = el('article');
  page.append(el('h1', document.title));
  for (const b of blocks) {
    if (b.tagName === 'IMG') { const i = el('img'); i.src = b.currentSrc || b.src; page.append(i); }
    else page.append(el(b.tagName.toLowerCase(), b.innerText));
  }
  let size = 19;
  const bar = el('nav');
  for (const [label, run] of [['A−', () => size -= 2], ['A+', () => size += 2], ['✕', () => host.remove()]]) {
    const b = el('button', label);
    b.onclick = () => { run(); page.style.fontSize = size + 'px'; };
    bar.append(b);
  }
  shadow.append(el('style', ':host{background:#f7f3ea;color:#222}@media(prefers-color-scheme:dark){:host{background:#222;color:#ddd}}' +
    'article{max-width:720px;margin:auto;padding:32px 20px;font:19px/1.9 "Segoe UI",Tahoma,serif}img{max-width:100%;height:auto}pre{white-space:pre-wrap}' +
    'nav{position:sticky;top:0;text-align:center;padding:8px}button{margin:0 4px;padding:6px 14px;border:0;border-radius:8px;cursor:pointer}' +
    '@media print{nav{display:none}}'), bar, page);
  host.append(el('style', '@media print{body{display:none!important}#tvx-reader{position:static!important}}'));
  document.documentElement.append(host);
})
