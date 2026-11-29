const compare = require('../lib/compare');
module.exports = (req, res) => {
  if (req.method !== 'POST') return res.status(405).setHeader('Allow','POST').end();
  if (!req.body?.HULU || !req.body?.HILIR) return res.status(400).end();
  return res.json(compare(req.body));
};
