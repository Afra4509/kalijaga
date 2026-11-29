const { existsSync, readFileSync } = require('node:fs');
const { join, resolve } = require('node:path');
const { gunzipSync } = require('node:zlib');
const { createAnalyzer } = require('../lib/jagakali_analyzer');

let cachedAnalyzer = null;
function getAnalyzer() {
  if (!cachedAnalyzer) {
    const p1 = resolve(__dirname, '..', 'lib', 'model_runtime.json.gz');
    const p2 = join(process.cwd(), 'lib', 'model_runtime.json.gz');
    const file = existsSync(p1) ? p1 : p2;
    const raw = readFileSync(file);
    const runtime = JSON.parse(gunzipSync(raw).toString('utf-8'));
    cachedAnalyzer = createAnalyzer(runtime);
  }
  return cachedAnalyzer;
}

module.exports = async function analyze(req, res) {
  if (req.method !== 'POST') {
    res.setHeader('Allow', 'POST');
    return res.status(405).json({ error: 'Method not allowed' });
  }
  try {
    const body = typeof req.body === 'string' ? JSON.parse(req.body) : (req.body || {});
    const analyzer = getAnalyzer();
    const hulu = Array.isArray(body.hulu) ? body.hulu : [];
    const hilir = Array.isArray(body.hilir) ? body.hilir : [];
    if (!hulu.length || !hilir.length) {
      return res.status(400).json({ error: 'Butuh array hulu dan hilir' });
    }
    if (body.mode === 'timeline') {
      const timeline = analyzer.analyzeTimeline(hulu, hilir, body.rules || null);
      return res.status(200).json({ threshold: analyzer.config.threshold, timeline });
    }
    const result = analyzer.analyzeLatest(hulu, hilir, body.rules || null);
    if (!result) return res.status(200).json({ pending: true });
    return res.status(200).json(result);
  } catch (err) {
    return res.status(500).json({ error: err.message || 'Gagal menjalankan model' });
  }
};
