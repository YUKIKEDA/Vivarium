// Zero-dependency click-to-zoom lightbox for Mermaid diagrams rendered by @docusaurus/theme-mermaid.
const MIN_SCALE = 0.5;
const MAX_SCALE = 5.0;
const ZOOM_STEP = 0.25;

let activeCleanup = null;

function clampScale(value) {
  return Math.min(MAX_SCALE, Math.max(MIN_SCALE, Math.round(value * 100) / 100));
}

function measureNaturalSize(svg) {
  const vb = svg.viewBox && svg.viewBox.baseVal;
  if (vb && vb.width > 0 && vb.height > 0) {
    return { width: vb.width, height: vb.height };
  }
  const rect = svg.getBoundingClientRect();
  return {
    width: Math.max(rect.width, 320),
    height: Math.max(rect.height, 200),
  };
}

function makeButton(label, title, onClick) {
  const btn = document.createElement('button');
  btn.type = 'button';
  btn.className = 'vivarium-mermaid-btn';
  btn.textContent = label;
  btn.title = title;
  btn.setAttribute('aria-label', title);
  btn.addEventListener('click', onClick);
  return btn;
}

function openModal(sourceSvg) {
  if (activeCleanup) {
    activeCleanup();
  }

  const natural = measureNaturalSize(sourceSvg);
  const clone = sourceSvg.cloneNode(true);
  // Keep original SVG id intact so Mermaid's scoped <style>#id rules and markers continue to apply.
  clone.style.maxWidth = 'none';
  clone.style.maxHeight = 'none';
  clone.style.width = `${Math.ceil(natural.width)}px`;
  clone.style.height = `${Math.ceil(natural.height)}px`;

  // Fit the entire diagram comfortably in the viewport on initial open.
  const fitW = (window.innerWidth * 0.92) / natural.width;
  const fitH = ((window.innerHeight - 80) * 0.92) / natural.height;
  const initialScale = clampScale(Math.min(fitW, fitH, 2.5));

  let scale = initialScale;
  let tx = 0;
  let ty = 0;
  let dragging = false;
  let startX = 0;
  let startY = 0;
  let originX = 0;
  let originY = 0;

  const modal = document.createElement('div');
  modal.className = 'vivarium-mermaid-modal';
  modal.setAttribute('role', 'dialog');
  modal.setAttribute('aria-modal', 'true');
  modal.setAttribute('aria-label', '図の拡大表示');

  const toolbar = document.createElement('div');
  toolbar.className = 'vivarium-mermaid-toolbar';

  const title = document.createElement('span');
  title.className = 'vivarium-mermaid-title';
  title.textContent = '図の拡大表示（ホイールで拡大縮小・ドラッグで移動・Esc で閉じる）';

  const controls = document.createElement('div');
  controls.className = 'vivarium-mermaid-controls';

  const scaleLabel = document.createElement('span');
  scaleLabel.className = 'vivarium-mermaid-scale';

  const stage = document.createElement('div');
  stage.className = 'vivarium-mermaid-stage';

  const canvas = document.createElement('div');
  canvas.className = 'vivarium-mermaid-canvas';
  canvas.appendChild(clone);
  stage.appendChild(canvas);

  function applyTransform() {
    canvas.style.transform = `translate(${tx}px, ${ty}px) scale(${scale})`;
    scaleLabel.textContent = `${Math.round(scale * 100)}%`;
  }

  function setScale(next) {
    scale = clampScale(next);
    applyTransform();
  }

  function resetView() {
    scale = initialScale;
    tx = 0;
    ty = 0;
    applyTransform();
  }

  const prevOverflow = document.body.style.overflow;
  document.body.style.overflow = 'hidden';

  const onKeyDown = (ev) => {
    if (ev.key === 'Escape') {
      ev.preventDefault();
      close();
    } else if (ev.key === '+' || ev.key === '=') {
      setScale(scale + ZOOM_STEP);
    } else if (ev.key === '-') {
      setScale(scale - ZOOM_STEP);
    } else if (ev.key === '0') {
      resetView();
    }
  };

  const onWheel = (ev) => {
    ev.preventDefault();
    const delta = ev.deltaY < 0 ? ZOOM_STEP : -ZOOM_STEP;
    setScale(scale + delta);
  };

  const onPointerDown = (ev) => {
    if (ev.button !== 0) {
      return;
    }
    dragging = true;
    startX = ev.clientX;
    startY = ev.clientY;
    originX = tx;
    originY = ty;
    stage.classList.add('is-dragging');
    if (typeof stage.setPointerCapture === 'function') {
      stage.setPointerCapture(ev.pointerId);
    }
  };

  const onPointerMove = (ev) => {
    if (!dragging) {
      return;
    }
    tx = originX + (ev.clientX - startX);
    ty = originY + (ev.clientY - startY);
    applyTransform();
  };

  const onPointerUp = (ev) => {
    if (!dragging) {
      return;
    }
    dragging = false;
    stage.classList.remove('is-dragging');
    if (typeof stage.releasePointerCapture === 'function') {
      try {
        stage.releasePointerCapture(ev.pointerId);
      } catch {
        // Ignore if capture was already released.
      }
    }
  };

  const onStageClick = (ev) => {
    if (ev.target === stage && Math.abs(ev.clientX - startX) < 4 && Math.abs(ev.clientY - startY) < 4) {
      close();
    }
  };

  function close() {
    document.removeEventListener('keydown', onKeyDown);
    stage.removeEventListener('wheel', onWheel);
    stage.removeEventListener('pointerdown', onPointerDown);
    stage.removeEventListener('pointermove', onPointerMove);
    stage.removeEventListener('pointerup', onPointerUp);
    stage.removeEventListener('pointercancel', onPointerUp);
    stage.removeEventListener('click', onStageClick);
    document.body.style.overflow = prevOverflow;
    modal.remove();
    activeCleanup = null;
  }

  controls.appendChild(makeButton('−', '縮小', () => setScale(scale - ZOOM_STEP)));
  controls.appendChild(scaleLabel);
  controls.appendChild(makeButton('＋', '拡大', () => setScale(scale + ZOOM_STEP)));
  controls.appendChild(makeButton('リセット', '表示倍率をリセット', resetView));
  controls.appendChild(makeButton('×', '閉じる', close));

  toolbar.appendChild(title);
  toolbar.appendChild(controls);
  modal.appendChild(toolbar);
  modal.appendChild(stage);
  document.body.appendChild(modal);

  document.addEventListener('keydown', onKeyDown);
  stage.addEventListener('wheel', onWheel, { passive: false });
  stage.addEventListener('pointerdown', onPointerDown);
  stage.addEventListener('pointermove', onPointerMove);
  stage.addEventListener('pointerup', onPointerUp);
  stage.addEventListener('pointercancel', onPointerUp);
  stage.addEventListener('click', onStageClick);

  applyTransform();
  activeCleanup = close;
}

if (typeof window !== 'undefined' && typeof document !== 'undefined') {
  document.addEventListener('click', (ev) => {
    if (activeCleanup) {
      return;
    }
    const target = ev.target;
    if (!(target instanceof Element)) {
      return;
    }
    const container = target.closest('.docusaurus-mermaid-container');
    if (!container) {
      return;
    }
    const svg = container.querySelector('svg');
    if (!svg) {
      return;
    }
    openModal(svg);
  });
}
