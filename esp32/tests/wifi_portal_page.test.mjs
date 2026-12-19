// SPDX-License-Identifier: Apache-2.0
// Exercise the embedded page without real network access or a Wi-Fi password.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {runInNewContext} from 'node:vm';
import test from 'node:test';

const html = readFileSync(new URL('../main/wifi_portal.html', import.meta.url), 'utf8');
const script = html.match(/<script>([\s\S]*?)<\/script>/)[1];
const network = ' Café 🍵 <b> + & ';
function element() {
    const children = {};
    return {focus() {}, querySelector(key) { return children[key] ??= element(); }};
}
async function page() {
    const fields = Object.fromEntries(Array.from(html.matchAll(/id="(\w+)"/g), m => [m[1], element()]));
    const rows = [], posts = [];
    fields.list.appendChild = el => rows.push(el);
    const fetch = async (url, options) => {
        if (url === '/networks') return {json: async () => ({
            ticket: 'fixture', aps: [{ssid: network, lock: true}, {ssid: 'Open', lock: false}]
        })};
        posts.push({url, ...options, body: Buffer.from(options.body)});
        return {status: 202, ok: true};
    };
    runInNewContext(script, {
        document: {getElementById: id => fields[id], createElement: element},
        window: {addEventListener() {}}, fetch, TextEncoder
    });
    await new Promise(resolve => setImmediate(resolve));
    const submit = () => fields.form.onsubmit({preventDefault() {}});
    return {fields, rows, posts, submit};
}

test('the heading is the gadget\'s Settings > Wi-Fi title, with no brand or logo', () => {
    const h1 = html.match(/<h1>([\s\S]*?)<\/h1>/)[1];
    assert.equal(h1.replace(/<button[\s\S]*?<\/button>/, ''), 'Wi-Fi');
    assert.doesNotMatch(html.slice(0, html.indexOf('<script>')), /<svg|Muse Gadget/);
});

test('secured network, masked input, byte lengths and no credential in URL', async () => {
    const {fields, rows, posts, submit} = await page();
    assert.equal(rows[0].querySelector('span').textContent, network);
    rows[0].onclick();
    assert.equal(fields.pw.type, 'password');
    fields.pw.value = 'short';
    await submit();
    assert.equal(posts.length, 0);
    fields.pw.value = ' #fake&+ pass';
    await submit();
    assert.equal(posts[0].method, 'POST');
    assert.equal(posts[0].url, '/join');
    assert.equal(posts[0].headers['X-Muse-Setup'], 'fixture');
    assert.equal(posts[0].body[0], Buffer.byteLength(network));
    assert.equal(posts[0].body.subarray(1).toString(), network + ' #fake&+ pass');
    assert.equal(fields.pw.value, '');
    assert.equal(fields.done.hidden, false);
    assert.equal(fields.back.hidden, true);
    assert.match(fields.result.textContent, /Confirm on your gadget/);
});

test('switching to an open network clears the previous password', async () => {
    const {fields, rows, posts, submit} = await page();
    assert.notEqual(fields.back.hidden, false);
    rows[0].onclick();
    assert.equal(fields.back.hidden, false);
    fields.pw.value = 'fake test';
    fields.back.onclick();
    assert.equal(fields.back.hidden, true);
    assert.equal(fields.pw.value, '');
    rows[1].onclick();
    assert.equal(fields.pwbox.hidden, true);
    await submit();
    assert.equal(posts[0].body.toString(), '\x04Open');
});

test('manual name validation counts encoded bytes', async () => {
    const {fields, rows, posts, submit} = await page();
    rows[2].onclick();
    fields.ssid.value = '£'.repeat(17);
    fields.pw.value = 'fixture!';
    await submit();
    assert.equal(posts.length, 0);
    fields.ssid.value = '£'.repeat(16);
    await submit();
    assert.equal(posts[0].body[0], 32);
});
