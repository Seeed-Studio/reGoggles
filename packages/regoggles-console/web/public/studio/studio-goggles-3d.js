import * as THREE from './vendor/three/three.module.js';
import { GLTFLoader } from './vendor/three/loaders/GLTFLoader.js';
import { DRACOLoader } from './vendor/three/loaders/DRACOLoader.js';
import { RoomEnvironment } from './vendor/three/environments/RoomEnvironment.js';

let cachedWovenTextures = null;

function getWovenStrapTextures() {
  if (cachedWovenTextures) return cachedWovenTextures;

  const size = 256;
  const numCells = 16;
  const sinTable = new Float32Array(size);
  const cosTable = new Float32Array(size);
  const sin4Table = new Float32Array(size);
  const cellX = new Int32Array(size);
  const cellY = new Int32Array(size);

  for (let i = 0; i < size; i++) {
    const f = ((i / size) * numCells) % 1;
    sinTable[i] = Math.sin(f * Math.PI);
    cosTable[i] = Math.cos(f * Math.PI);
    sin4Table[i] = Math.sin(f * Math.PI * 4);
    cellX[i] = Math.floor((i / size) * numCells);
    cellY[i] = Math.floor((i / size) * numCells);
  }

  const getHeight = (x, y) => {
    const isWarp = (cellX[x] + cellY[y]) % 2 === 0;
    const h = isWarp
      ? Math.pow(Math.max(0, sinTable[x]), 0.72) * 0.88 + cosTable[y] * 0.16 + sin4Table[x] * 0.04
      : Math.pow(Math.max(0, sinTable[y]), 0.72) * 0.88 - cosTable[x] * 0.16 + sin4Table[y] * 0.04;
    return h < 0 ? 0 : h > 1 ? 1 : h;
  };

  const colorCanvas = document.createElement('canvas');
  colorCanvas.width = colorCanvas.height = size;
  const colorCtx = colorCanvas.getContext('2d');
  const colorImg = colorCtx.createImageData(size, size);

  const normalCanvas = document.createElement('canvas');
  normalCanvas.width = normalCanvas.height = size;
  const normalCtx = normalCanvas.getContext('2d');
  const normalImg = normalCtx.createImageData(size, size);

  const baseR = 124, baseG = 168, baseB = 24;
  for (let y = 0; y < size; y++) {
    for (let x = 0; x < size; x++) {
      const idx = (y * size + x) * 4;
      const h = getHeight(x, y);
      const shade = 0.72 + h * 0.38;
      colorImg.data[idx] = Math.min(255, (baseR * shade + 0.5) | 0);
      colorImg.data[idx + 1] = Math.min(255, (baseG * shade + 0.5) | 0);
      colorImg.data[idx + 2] = Math.min(255, (baseB * shade + 0.5) | 0);
      colorImg.data[idx + 3] = 255;

      const x0 = (x - 1 + size) & (size - 1);
      const x1 = (x + 1) & (size - 1);
      const y0 = (y - 1 + size) & (size - 1);
      const y1 = (y + 1) & (size - 1);
      const dx = (getHeight(x1, y) - getHeight(x0, y)) * 3.5;
      const dy = (getHeight(x, y1) - getHeight(x, y0)) * 3.5;
      const invLen = 1 / Math.sqrt(dx * dx + dy * dy + 1);

      normalImg.data[idx] = ((-dx * invLen * 0.5 + 0.5) * 255 + 0.5) | 0;
      normalImg.data[idx + 1] = ((-dy * invLen * 0.5 + 0.5) * 255 + 0.5) | 0;
      normalImg.data[idx + 2] = ((invLen * 0.5 + 0.5) * 255 + 0.5) | 0;
      normalImg.data[idx + 3] = 255;
    }
  }

  colorCtx.putImageData(colorImg, 0, 0);
  normalCtx.putImageData(normalImg, 0, 0);

  const colorTexture = new THREE.CanvasTexture(colorCanvas);
  colorTexture.wrapS = colorTexture.wrapT = THREE.RepeatWrapping;
  colorTexture.repeat.set(80, 24);
  colorTexture.colorSpace = THREE.SRGBColorSpace;

  const normalTexture = new THREE.CanvasTexture(normalCanvas);
  normalTexture.wrapS = normalTexture.wrapT = THREE.RepeatWrapping;
  normalTexture.repeat.set(80, 24);

  cachedWovenTextures = { colorTexture, normalTexture };
  return cachedWovenTextures;
}

export function mountGoggles3D(container, { onReady, interactive = false, preset = 'login' } = {}) {
  const isPcPreset = preset === 'pc' || interactive;
  const canvas = document.createElement('canvas');
  canvas.className = interactive ? 'studio-3d-canvas is-interactive' : 'studio-3d-canvas';
  if (!interactive) canvas.setAttribute('aria-hidden', 'true');
  container.append(canvas);

  const rect = container.getBoundingClientRect();
  const width = Math.max(1, Math.round(rect.width || 340));
  const height = Math.max(1, Math.round(rect.height || 200));

  const renderer = new THREE.WebGLRenderer({
    canvas,
    alpha: true,
    antialias: true,
    powerPreference: 'high-performance',
    logarithmicDepthBuffer: true,
  });
  renderer.setSize(width, height, false);
  renderer.setPixelRatio(Math.min(window.devicePixelRatio || 1, 2));
  renderer.outputColorSpace = THREE.SRGBColorSpace;
  renderer.toneMapping = THREE.ACESFilmicToneMapping;
  renderer.toneMappingExposure = 1.08;

  const scene = new THREE.Scene();
  const pmrem = new THREE.PMREMGenerator(renderer);
  scene.environment = pmrem.fromScene(new RoomEnvironment(), 0.04).texture;
  scene.environmentIntensity = 0.82;

  const camera = new THREE.PerspectiveCamera(34, width / height, 5, 5000);
  camera.position.set(0, 16, 730);
  camera.lookAt(0, 0, 0);

  // KeyShot-inspired studio lighting + cinematic sweep highlight
  scene.add(new THREE.AmbientLight(0xffffff, 0.85));

  const mainLight = new THREE.DirectionalLight(0xffffff, 1.55);
  mainLight.position.set(400, 500, 600);
  scene.add(mainLight);

  const fillLight = new THREE.DirectionalLight(0xcce2ec, 0.85);
  fillLight.position.set(-500, -100, 400);
  scene.add(fillLight);

  const limeRim = new THREE.DirectionalLight(0x92c81a, 0.9);
  limeRim.position.set(220, -260, -400);
  scene.add(limeRim);

  const sweepLight = new THREE.DirectionalLight(0xffffff, 1.25);
  sweepLight.position.set(-600, 320, 420);
  scene.add(sweepLight);

  const modelGroup = new THREE.Group();
  scene.add(modelGroup);

  const reducedMotion = matchMedia('(prefers-reduced-motion: reduce)').matches;

  // Commercial opening choreography: dramatic angled entrance -> hero pose
  const startPose = isPcPreset
    ? { rotX: 0.28, rotY: -0.95, rotZ: 0.0, posX: 0, posY: -64, scale: 0.9, camZ: 740 }
    : { rotX: 0.42, rotY: -1.32, rotZ: -0.08, posX: 48, posY: -86, scale: 0.86, camZ: 680 };
  const heroPose = isPcPreset
    ? { rotX: 0.16, rotY: -0.34, rotZ: 0.0, posX: 0, posY: -62, scale: 1.0, camZ: 640 }
    : { rotX: 0.15, rotY: -0.32, rotZ: 0.0, posX: 76, posY: -68, scale: 1.0, camZ: 560 };
  const durationMs = isPcPreset ? 1150 : 1950;

  let modelReady = false;
  let animStart = 0;
  let rafId = 0;

  // Interactive orbit state (only active when interactive === true)
  const orbit = {
    dragging: false,
    lastX: 0,
    lastY: 0,
    rotX: heroPose.rotX,
    rotY: heroPose.rotY,
    targetRotX: heroPose.rotX,
    targetRotY: heroPose.rotY,
    camZ: heroPose.camZ,
    targetCamZ: heroPose.camZ,
    rafId: 0,
  };

  function runOrbitLoop() {
    if (!modelReady) return;
    const dx = orbit.targetRotX - orbit.rotX;
    const dy = orbit.targetRotY - orbit.rotY;
    const dz = orbit.targetCamZ - orbit.camZ;
    orbit.rotX += dx * 0.14;
    orbit.rotY += dy * 0.14;
    orbit.camZ += dz * 0.14;
    modelGroup.rotation.set(orbit.rotX, orbit.rotY, 0);
    camera.position.z = orbit.camZ;
    renderer.render(scene, camera);
    if (orbit.dragging || Math.abs(dx) > 0.0008 || Math.abs(dy) > 0.0008 || Math.abs(dz) > 0.35) {
      orbit.rafId = requestAnimationFrame(runOrbitLoop);
    } else {
      orbit.rafId = 0;
    }
  }

  function kickOrbit() {
    if (rafId) {
      cancelAnimationFrame(rafId);
      rafId = 0;
      orbit.rotX = modelGroup.rotation.x;
      orbit.rotY = modelGroup.rotation.y;
      orbit.camZ = camera.position.z;
    }
    if (!orbit.rafId) orbit.rafId = requestAnimationFrame(runOrbitLoop);
  }

  if (interactive) {
    canvas.addEventListener('pointerdown', e => {
      if (!modelReady) return;
      orbit.dragging = true;
      orbit.lastX = e.clientX;
      orbit.lastY = e.clientY;
      canvas.classList.add('is-dragging');
      canvas.setPointerCapture(e.pointerId);
      kickOrbit();
    });
    canvas.addEventListener('pointermove', e => {
      if (!orbit.dragging) return;
      const dx = e.clientX - orbit.lastX;
      const dy = e.clientY - orbit.lastY;
      orbit.lastX = e.clientX;
      orbit.lastY = e.clientY;
      orbit.targetRotY += dx * 0.0085;
      orbit.targetRotX = Math.max(-0.85, Math.min(0.95, orbit.targetRotX + dy * 0.0075));
      kickOrbit();
    });
    const endDrag = () => {
      orbit.dragging = false;
      canvas.classList.remove('is-dragging');
    };
    canvas.addEventListener('pointerup', endDrag);
    canvas.addEventListener('pointercancel', endDrag);
    canvas.addEventListener('wheel', e => {
      if (!modelReady) return;
      e.preventDefault();
      orbit.targetCamZ = Math.max(440, Math.min(900, orbit.targetCamZ + e.deltaY * 0.45));
      kickOrbit();
    }, { passive: false });
    canvas.addEventListener('dblclick', () => {
      if (!modelReady) return;
      orbit.targetRotX = heroPose.rotX;
      orbit.targetRotY = heroPose.rotY;
      orbit.targetCamZ = heroPose.camZ;
      kickOrbit();
    });
  }

  const lerp = (a, b, t) => a + (b - a) * t;
  const easeOutQuint = t => 1 - Math.pow(1 - t, 5);
  const easeOutCubic = t => 1 - Math.pow(1 - t, 3);

  function applyPose(progress) {
    const e = easeOutQuint(progress);
    const eSweep = easeOutCubic(progress);
    modelGroup.rotation.set(
      lerp(startPose.rotX, heroPose.rotX, e),
      lerp(startPose.rotY, heroPose.rotY, e),
      lerp(startPose.rotZ, heroPose.rotZ, e),
    );
    modelGroup.position.x = lerp(startPose.posX, heroPose.posX, e);
    modelGroup.position.y = lerp(startPose.posY, heroPose.posY, e);
    modelGroup.scale.setScalar(lerp(startPose.scale, heroPose.scale, e));
    camera.position.z = lerp(startPose.camZ, heroPose.camZ, e);
    // Subtle studio light sweep across the visor during entrance, settling into balanced top-right rim
    sweepLight.position.x = lerp(-620, 180, eSweep);
    sweepLight.intensity = lerp(1.5, 0.75, eSweep);
    renderer.render(scene, camera);
  }

  function playReveal() {
    if (!modelReady) return;
    cancelAnimationFrame(rafId);
    if (reducedMotion) {
      applyPose(1);
      return;
    }
    animStart = performance.now();
    const step = now => {
      const progress = Math.min(1, (now - animStart) / durationMs);
      applyPose(progress);
      if (progress < 1) {
        rafId = requestAnimationFrame(step);
      } else {
        rafId = 0;
      }
    };
    rafId = requestAnimationFrame(step);
  }

  // Resize observer
  const resize = () => {
    const r = container.getBoundingClientRect();
    if (r.width < 10 || r.height < 10) return;
    camera.aspect = r.width / r.height;
    camera.updateProjectionMatrix();
    renderer.setSize(Math.round(r.width), Math.round(r.height), false);
    if (modelReady && !rafId) renderer.render(scene, camera);
  };
  new ResizeObserver(resize).observe(container);

  // Load Draco GLB
  const loader = new GLTFLoader();
  const draco = new DRACOLoader();
  draco.setDecoderPath(new URL('./vendor/draco/gltf/', import.meta.url).href);
  loader.setDRACOLoader(draco);

  loader.load(
    new URL('./assets/models/reGoggles-render-hq.glb?v=clean', import.meta.url).href,
    gltf => {
      const raw = gltf.scene;
      const box = new THREE.Box3().setFromObject(raw);
      const center = box.getCenter(new THREE.Vector3());
      const size = box.getSize(new THREE.Vector3());
      raw.position.sub(center);

      const maxDim = Math.max(size.x, size.y, size.z) || 1;
      raw.scale.setScalar(630 / maxDim);

      raw.traverse(child => {
        if (!child.isMesh || !child.geometry) return;
        const meshName = (child.name || '').toLowerCase();
        const matName = (child.material?.name || '').toLowerCase();
        if (matName.includes('glass') || matName.includes('translucent')) {
          child.material.transparent = true;
          child.material.depthWrite = false;
          child.renderOrder = 3;
        } else if (matName.includes('silkscreen')) {
          child.material.transparent = false;
          child.material.depthWrite = true;
          child.material.polygonOffset = true;
          child.material.polygonOffsetFactor = -2;
          child.material.polygonOffsetUnits = -4;
          child.renderOrder = 2;
        } else if (matName.includes('strap') || meshName.includes('strap')) {
          const { colorTexture, normalTexture } = getWovenStrapTextures();
          child.material = new THREE.MeshStandardMaterial({
            name: 'strap_lime_woven',
            map: colorTexture,
            normalMap: normalTexture,
            normalScale: new THREE.Vector2(2.0, 2.0),
            roughness: 0.84,
            metalness: 0.02,
            side: THREE.DoubleSide,
          });
          child.renderOrder = 1;
        } else if (child.material) {
          child.material.transparent = false;
          child.material.depthWrite = true;
          child.renderOrder = 1;
        }
        if (child.material) child.material.side = THREE.DoubleSide;
      });

      modelGroup.add(raw);
      modelReady = true;
      resize();
      applyPose(reducedMotion ? 1 : 0);
      onReady?.();
      playReveal();
    },
    undefined,
    err => {
      console.warn('3D model failed to load, keeping static fallback:', err);
    },
  );

  return {
    replay: playReveal,
    dispose: () => {
      cancelAnimationFrame(rafId);
      renderer.dispose();
    },
  };
}

