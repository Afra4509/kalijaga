const mqtt = require('mqtt');
const brokerCA = require('../lib/broker-ca.json');
const { rootCertificates } = require('node:tls');

module.exports = async function live(req, res) {
  if (req.method !== 'GET') {
    res.setHeader('Allow', 'GET');
    return res.status(405).end();
  }

  const { MQTT_HOST, MQTT_TLS_PORT, MQTT_USERNAME, MQTT_PASSWORD, MQTT_PREFIX } = process.env;
  res.writeHead(200, {
    'Content-Type': 'text/event-stream; charset=utf-8',
    'Cache-Control': 'no-store, no-transform'
  });
  function report(message) {
    res.write('event: problem\ndata: ' + JSON.stringify(message) + '\n\n');
  }
  const missing = Object.entries({ MQTT_HOST, MQTT_USERNAME, MQTT_PASSWORD, MQTT_PREFIX })
    .filter(([, value]) => !value).map(([key]) => key);
  if (missing.length || /[+#]/.test(MQTT_PREFIX)) {
    report(missing.length ? 'Isi environment variable Vercel: ' + missing.join(', ') + ', lalu redeploy.' : 'Periksa MQTT_PREFIX di Vercel.');
    return res.end();
  }
  const topics = ['node/HULU', 'node/HILIR', 'analisis'].map(name => MQTT_PREFIX + '/' + name);
  let client;
  try {
    client = mqtt.connect({
      protocol: 'mqtts',
      host: MQTT_HOST,
      port: Number(MQTT_TLS_PORT || 8883),
      username: MQTT_USERNAME,
      password: MQTT_PASSWORD,
      ca: [...rootCertificates, brokerCA],
      reconnectPeriod: 0,
      connectTimeout: 8000
    });
  } catch {
    report('Inisialisasi MQTT gagal. Periksa konfigurasi koneksi di Vercel.');
    return res.end();
  }

  res.write('retry: 2000\n\n');
  await new Promise(resolve => {
    let finished = false;
    const timeout = setTimeout(finish, 54000);
    function finish() {
      if (finished) return;
      finished = true;
      clearTimeout(timeout);
      client.end(true);
      res.end();
      resolve();
    }
    res.once('close', finish);
    client.once('close', finish);
    client.on('error', err => {
      if (finished) return;
      report([4, 5].includes(err.code) ? 'Broker menolak login MQTT dari Vercel.' : 'Vercel gagal terhubung ke broker. Periksa host, port TLS, dan sertifikat.');
      finish();
    });
    client.on('connect', () => {
      client.subscribe(topics, (error, grants) => {
        if (finished) return;
        if (error || !grants || grants.length !== topics.length || grants.some(g => g.qos > 2)) {
          report('Gagal subscribe. Periksa izin baca akun MQTT untuk topik dashboard.');
          return finish();
        }
        res.write('event: ready\ndata: {}\n\n');
      });
    });
    client.on('message', (topic, payload) => {
      if (!finished && topics.includes(topic)) {
        res.write('data: ' + JSON.stringify([topic, payload.toString()]) + '\n\n');
      }
    });
  });
};
