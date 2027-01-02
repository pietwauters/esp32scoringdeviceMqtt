'use strict';
// Started by run.sh.
// The box's real pairing code against the real authenticator, without a broker.
const cp = require('child_process'), fs = require('fs'), os = require('os'), path = require('path');
const readline = require('readline');
const test = require('node:test'), assert = require('node:assert/strict');
const [program, authenticator] = [process.env.TIER_A_PROGRAM, process.env.AUTHENTICATOR];

const data = fs.mkdtempSync(path.join(os.tmpdir(), 'tier-a-'));
test.after(() => fs.rmSync(data, { recursive: true, force: true }));
fs.mkdirSync(path.join(data, 'tls'));
process.env.AUTHENTICATOR_DATA_DIR = data;
cp.execFileSync('bash', [path.join(authenticator, 'scripts/generate-tls-cert.sh')],
  { env: { ...process.env, TLS_DIR: path.join(data, 'server'), CA_DIR: path.join(data, 'tls') }, stdio: 'pipe' });
const Provisioning = require(path.join(authenticator, 'provisioning.js'));
const { handleProvisionRequest } = require(path.join(authenticator, 'mqttProvisioning.js'));
const Slots = require(path.join(authenticator, 'slots.js'));
Slots.markInstalled(Slots.prepare().map((s) => s.name));

const code = () => Provisioning.createTicket('apparatus', 'x').code;
async function ask(request) {
  let answer = null;
  await handleProvisionRequest(Buffer.from(request), (topic, body) => { answer = JSON.stringify(body); });
  return answer;
}
function box(t) {
  const p = cp.spawn(program, [], { stdio: ['pipe', 'pipe', 'inherit'] });
  t.after(() => p.kill());
  const lines = readline.createInterface({ input: p.stdout })[Symbol.asyncIterator]();
  // { sent, published, result, stored, mode }
  return async (command) => {
    p.stdin.write(`${command}\n`);
    const r = {};
    for (;;) {
      const { value, done } = await lines.next();
      if (done) throw new Error(`the program stopped at: ${command}`);
      const [word, ...rest] = value.split(' ');
      if (word === 'SENT') r.sent = rest[0] === '1';
      if (word === 'PUBLISH') r.published = rest.join(' ');
      if (word === 'DONE') return Object.assign(r, { result: rest[0], stored: rest[1], mode: rest[2] });
    }
  };
}

test('pairing, and the authenticator names the same key', async (t) => {
  const b = box(t);
  await b('connect');
  const { published } = await b(`request ${code()}`);
  const answer = await ask(published);
  assert.match(JSON.parse(answer).key_fingerprint, /^[0-9a-f]{64}$/);
  const r = await b(`answer ${answer}`);
  assert.deepEqual([r.result, r.stored], ['Granted', 'pair']);
  const again = await b(`answer ${answer}`);
  assert.deepEqual([again.result, again.stored], ['Granted', 'pair'], 'a second delivery changes nothing');
});

test('a lost grant: the same request again, and the same certificate', async (t) => {
  const b = box(t);
  await b('connect');
  const { published } = await b(`request ${code()}`);
  const lost = JSON.parse(await ask(published));
  await b('drop');
  assert.equal((await b('wait 120')).result, 'Waiting');
  assert.equal((await b('request 000000')).sent, false, 'still busy');
  const again = await b('connect');
  assert.equal(again.published, published);
  const answer = await ask(again.published);
  assert.equal(JSON.parse(answer).cert, lost.cert);
  assert.deepEqual([(await b(`answer ${answer}`)).result, (await b('connect')).published], ['Granted', undefined]);
});

test('the same over an anonymous connection', async (t) => {
  const b = box(t);
  await b('connect');
  const first = await b(`request ${code()}`);
  await b(`answer ${await ask(first.published)}`);
  await b('drop'); // and the broker refuses this certificate from now on
  assert.equal((await b(`request ${code()}`)).sent, true);
  assert.equal((await b('service')).mode, 'anonymous');
  const { published } = await b('connect');
  await ask(published); // lost
  await b('drop');
  await b('wait 60');
  assert.equal((await b('service')).mode, 'anonymous');
  const again = await b('connect');
  assert.equal(again.published, published);
  assert.equal((await b(`answer ${await ask(again.published)}`)).result, 'Granted');
  const end = await b('service');
  assert.deepEqual([end.mode, end.stored], ['normal', 'pair']);
});

test('no answer', async (t) => {
  const b = box(t);
  await b('connect');
  await b('request 000000');
  assert.equal((await b('wait 29')).result, 'Waiting');
  assert.equal((await b('wait 2')).result, 'NoAnswer', 'the connection works: no reason to wait longer');
  await b('request 000000');
  await b('drop');
  await b('wait 239');
  assert.equal((await b('wait 2')).result, 'NoAnswer', 'four minutes in all');
  assert.equal((await b('connect')).published, undefined);
});

test('without an authenticator, an anonymous request ends after 30 s', async (t) => {
  const b = box(t);
  await b('connect');
  await b(`answer ${await ask((await b(`request ${code()}`)).published)}`);
  await b('drop');
  await b(`request ${code()}`);
  await b('service');
  await b('wait 31'); // no broker either
  const r = await b('service');
  assert.deepEqual([r.result, r.mode, r.stored], ['NoAnswer', 'normal', 'pair']);
});

test('answers for another key are ignored', async (t) => {
  const [b, other] = [box(t), box(t)]; // the same device_id
  for (const x of [b, other]) await x('connect');
  const mine = (await b(`request ${code()}`)).published;
  const theirs = (await other(`request ${code()}`)).published;
  const granted = await ask(theirs);
  const denied = await ask(JSON.stringify({ ...JSON.parse(theirs), code: '000000' }));
  for (const answer of [granted, denied]) {
    const r = await b(`answer ${answer}`);
    assert.deepEqual([r.result, r.stored], ['Waiting', 'none']);
  }
  // From an authenticator before 1.1.0, without the field
  const { key_fingerprint: _, ...old } = JSON.parse(granted);
  const r = await b(`answer ${JSON.stringify(old)}`);
  assert.deepEqual([r.result, r.stored], ['Waiting', 'none']);
  const own = JSON.parse(await ask(mine));
  delete own.key_fingerprint;
  assert.deepEqual(Object.values(await b(`answer ${JSON.stringify(own)}`)), ['Granted', 'pair', 'normal']);
});

test('refusals', async (t) => {
  const b = box(t);
  await b('connect');
  const { published } = await b('request 000000');
  assert.equal((await b(`answer ${await ask(published)}`)).result, 'DeniedCode');
  assert.equal((await b('connect')).published, undefined, 'not again by itself');
  const next = await b(`request ${code()}`);
  const answer = JSON.parse(await ask(next.published));
  const r = await b(`answer ${JSON.stringify({ ...answer, role: 'remote' })}`);
  assert.deepEqual([r.result, r.stored], ['DeniedOther', 'none']);
});
