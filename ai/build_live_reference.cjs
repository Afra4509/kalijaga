// Run with Node after updating the training CSV. Days 22–30 remain held out.
const fs = require('node:fs');
const path = require('node:path');
const file = 'jagakali_training_30hari_clean.csv';
const fields = ['ph', 'temperature_c', 'turbidity_ntu', 'tds_ppm_est', 'water_level_cm'];
const lines = fs.readFileSync(path.join(__dirname, '../data', file), 'utf8').trim().split(/\r?\n/);
const header = lines.shift().split(',');
const columns = fields.map(key => header.indexOf(key));
const cutoff = Date.parse(lines[0].split(',')[0]) + 21 * 86400000;
const nodes = {};
for (const node of ['HULU', 'HILIR']) {
  const samples = fields.map(() => []);
  for (const line of lines) {
    const row = line.split(',');
    if (row[1] !== node || row[7] !== 'normal' || row[8] !== 'normal' || Date.parse(row[0]) >= cutoff) continue;
    columns.forEach((column, i) => {
      if (row[column]?.trim() && Number.isFinite(Number(row[column]))) samples[i].push(Number(row[column]));
    });
  }
  nodes[node] = Object.fromEntries(fields.map((key, i) => {
    const sorted = samples[i].sort((a, b) => a-b);
    if (!sorted.length) throw new Error('Missing training samples: ' + node + ' ' + key);
    return [key, {low: sorted[Math.floor((sorted.length-1)*0.005)], high: sorted[Math.ceil((sorted.length-1)*0.995)], samples: sorted.length}];
  }));
}
fs.writeFileSync(path.join(__dirname, '../vercel-app/lib/reference.json'), JSON.stringify({file, days:21, nodes}, null, 2)+'\n');
