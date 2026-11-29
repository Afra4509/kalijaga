const reference = require('./reference.json');
const names = {ph:'pH', temperature_c:'suhu', turbidity_ntu:'kekeruhan', tds_ppm_est:'TDS', water_level_cm:'tinggi air'};

module.exports = function compare(pair) {
  const outside = [];
  const missing = [];
  const delta = {};
  for (const [key, name] of Object.entries(names)) {
    for (const node of ['HULU', 'HILIR']) {
      const value = pair[node]?.[key];
      if (!Number.isFinite(value)) {
        missing.push(node + ' ' + name);
        continue;
      }
      const {low, high} = reference.nodes[node][key];
      if (value < low || value > high) outside.push({node, key, name, value, low, high});
    }
    if (Number.isFinite(pair.HULU?.[key]) && Number.isFinite(pair.HILIR?.[key])) delta[key] = pair.HILIR[key]-pair.HULU[key];
  }
  const first = outside[0];
  const message = first ? outside.map(p => p.name+' '+p.node+' '+p.value+' (acuan '+p.low+'–'+p.high+')').join(', ')+'.' : 'Seluruh pembacaan berada dalam rentang referensi.';
  return {
    source:'dataset', status:missing.length?'MENUNGGU':first?'WASPADA':'AMAN',
    anomaly_score:missing.length?null:outside.length/10, threshold:null, tau_min:0, delta,
    N_t:outside.length, node:first?.node||'HILIR', params:outside.filter(p=>p.node===first?.node).map(p=>p.key),
    pattern:missing.length?'Data belum lengkap':first?'Di luar rentang dataset':'Dalam rentang dataset',
    message:missing.length?'Menunggu pembacaan valid: '+missing.join(', ')+'.':message
  };
};
