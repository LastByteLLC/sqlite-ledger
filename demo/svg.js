// Draws an MMR (from merkle.js buildMmr) as SVG. Shared by the Intro, Walkthrough and
// Playground tabs; the classes are styled in index.html.
//   selected  leaf index whose path to its peak is highlighted
//   proof     hashes of the proof's sibling nodes
//   flagged   leaf indexes a check reported
//   mark      Map of node index -> extra class ('fresh', 'old', ...)
export function treeSvg(mmr, { selected = -1, proof = [], flagged = new Set(), mark = new Map() } = {}) {
  const { nodes, peaks } = mmr;
  const n = nodes.filter((x) => !x.left).length;
  if (!n) return '';
  const proofHashes = new Set(proof);
  // A node that doesn't match its children, or a flagged leaf, makes everything above it untrusted.
  const broken = (node) => node.bad || (!node.left && flagged.has(node.lo));
  const untrusted = new Set();
  for (const node of nodes) if (broken(node)) for (let p = node.parent; p; p = p.parent) untrusted.add(p);

  const CW = n <= 8 ? 84 : n <= 16 ? 62 : n <= 32 ? 40 : n <= 64 ? 24 : 14;
  const chars = n <= 8 ? 8 : n <= 16 ? 6 : n <= 32 ? 4 : 0;
  const NW = Math.max(CW - 8, 8);
  const NH = chars ? 22 : 12;
  const RH = chars ? 50 : 30;
  const H = Math.max(...peaks.map((p) => p.height));
  const top = 24;
  const pos = (node) => ({ x: ((node.lo + node.hi) / 2) * CW, y: top + (H - node.height) * RH });
  const onPath = (node) => selected >= node.lo && selected < node.hi;
  const peakSet = new Set(peaks);

  let edges = '';
  let svgNodes = '';
  for (const node of nodes) {
    const p = pos(node);
    const cls = broken(node)
      ? 'bad'
      : onPath(node)
        ? 'path'
        : proofHashes.has(node.hash)
          ? 'sib'
          : untrusted.has(node)
            ? 'untrusted'
            : (mark.get(node.index) ?? '');
    const leaf = node.left || !node.hash ? '' : `data-leaf="${node.lo}" style="cursor:pointer"`;
    svgNodes += `<g class="n ${cls}${peakSet.has(node) ? ' peak' : ''}" ${leaf}><title>node ${node.index}${
      peakSet.has(node) ? ' (peak)' : ''
    }${!node.left && !node.hash ? ' — entry missing' : node.bad ? ' — stored hash does not match its children' : ''}: ${node.hash ?? 'missing'}</title>
      <rect x="${p.x - NW / 2}" y="${p.y}" width="${NW}" height="${NH}" rx="4"></rect>
      ${chars ? `<text x="${p.x}" y="${p.y + NH / 2}">${(node.hash ?? '----').slice(0, chars)}</text>` : ''}</g>`;
    if (!node.left) {
      if (n <= 32) svgNodes += `<text class="leaflabel" x="${p.x}" y="${p.y + NH + 13}">#${node.lo}</text>`;
      continue;
    }
    for (const child of [node.left, node.right]) {
      const c = pos(child);
      const ecls = broken(child) || node.bad ? 'bad' : onPath(child) ? 'path' : '';
      edges += `<line class="edge ${ecls}" x1="${p.x}" y1="${p.y + NH}" x2="${c.x}" y2="${c.y}"></line>`;
    }
  }
  const W = n * CW;
  const svgH = top + H * RH + NH + 20;
  const labels = peaks.map((p) => `<text class="rootlabel" x="${pos(p).x}" y="${pos(p).y - 7}">peak</text>`).join('');
  return `<svg width="${W}" height="${svgH}" viewBox="0 0 ${W} ${svgH}" role="img" aria-label="Merkle mountain range with ${n} leaves">
    ${labels}${edges}${svgNodes}</svg>`;
}
