#!/bin/sh
# Checks lnome-plan/guide/index.html: script syntax, page links, graph links, edges, bounds, overlaps.
# Usage: .claude/skills/lnome-guide/check.sh   (from the repo root, or give the html path)
set -e
html=${1:-lnome-plan/guide/index.html}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

s=$(grep -n '^<script>$' "$html" | tail -1 | cut -d: -f1)
e=$(grep -n '^</script>$' "$html" | tail -1 | cut -d: -f1)
sed -n "$((s + 1)),$((e - 1))p" "$html" > "$tmp/guide.js"
node --check "$tmp/guide.js"

gs=$(grep -n '^const G={$' "$tmp/guide.js" | cut -d: -f1)
ge=$(awk -v s="$gs" 'NR > s && /^};$/ { print NR; exit }' "$tmp/guide.js")
sed -n "${gs},${ge}p" "$tmp/guide.js" > "$tmp/g.js"
cat >> "$tmp/g.js" <<'EOF'
const html = require('fs').readFileSync(process.argv[2], 'utf8');
const ids = new Set([...html.matchAll(/id="([^"]+)"/g)].map(m => m[1]));
const pages = new Set([...html.matchAll(/<section class="pg" id="([^"]+)"/g)].map(m => m[1]));
const used = new Set([...html.matchAll(/data-g="([^"]+)"/g)].map(m => m[1]));
const r = { pages: pages.size, graphs: Object.keys(G).length, brokenHref: [], brokenUp: [], missingGraph: [],
	unusedGraph: [], brokenGo: [], badEdges: [], outOfBounds: [], overlaps: [] };
for (const m of html.matchAll(/href="#([^"]+)"/g)) if (!m[1].startsWith("$") && !pages.has(m[1]) && !ids.has(m[1])) r.brokenHref.push(m[1]);
for (const m of html.matchAll(/id="([^"]+)" data-t="[^"]*" data-up="([^"]*)"/g)) if (m[2] && !pages.has(m[2])) r.brokenUp.push(m[1] + '→' + m[2]);
for (const k of used) if (!G[k]) r.missingGraph.push(k);
for (const k of Object.keys(G)) if (!used.has(k)) r.unusedGraph.push(k);
const H = n => { const l = n[5] ? n[5].split('|').length : 0; return n[7] === 'bus' ? 40 : l ? 30 + 16 * l : 44; };
for (const [k, g] of Object.entries(G)) {
	const s = new Set(g.n.map(n => n[0]));
	for (const n of g.n) {
		const go = n[6];
		if (go && !ids.has(go.replace(/^@/, ''))) r.brokenGo.push(k + ':' + n[0] + '→' + go);
		if (n[1] + n[3] > g.w || n[2] + H(n) > g.h) r.outOfBounds.push(k + ':' + n[0]);
		if (n[7] && !['core', 'ext', 'file', 'bus'].includes(n[7])) r.brokenGo.push(k + ':' + n[0] + ' kind "' + n[7] + '"');
	}
	for (const e of g.e) if (!s.has(e[0]) || !s.has(e[1])) r.badEdges.push(k + ':' + e[0] + '>' + e[1]);
	for (let i = 0; i < g.n.length; i++)
		for (let j = i + 1; j < g.n.length; j++) {
			const a = g.n[i], b = g.n[j];
			if (a[1] < b[1] + b[3] && b[1] < a[1] + a[3] && a[2] < b[2] + H(b) && b[2] < a[2] + H(a))
				r.overlaps.push(k + ':' + a[0] + '/' + b[0]);
		}
}
const bad = Object.entries(r).filter(([k, v]) => Array.isArray(v) && v.length && k !== 'unusedGraph');
console.log(JSON.stringify(r, null, 1));
process.exit(bad.length ? 1 : 0);
EOF
node "$tmp/g.js" "$html" && echo "guide OK"
