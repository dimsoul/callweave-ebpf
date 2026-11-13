// SPDX-License-Identifier: MIT
// Offline rendering-logic test, intentionally not a browser/CSS layout test.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

class Element {
  constructor(tag) {
    this.tag = tag; this.children = []; this.attrs = {}; this.style = {};
    this.classList = {toggle() {}}; this.text = ''; this.hidden = false;
  }
  setAttribute(key, value) { this.attrs[key] = String(value); }
  getAttribute(key) { return this.attrs[key]; }
  appendChild(child) { this.children.push(child); return child; }
  append(...children) { this.children.push(...children); }
  replaceChildren(...children) { this.text = ''; this.children = children; }
  set textContent(value) { this.text = String(value); this.children = []; }
  get textContent() { return this.text + this.children.map(c => c.textContent).join(' '); }
  set innerHTML(value) { this.textContent = value; }
  focus() {}
}

function testReport(file) {
  const html = fs.readFileSync(file, 'utf8');
  const script = html.match(/<script>([\s\S]*?)<\/script>/)[1];
  const elements = new Map();
  const document = {
    getElementById(id) {
      if (!elements.has(id)) elements.set(id, new Element('div'));
      return elements.get(id);
    },
    createElement: tag => new Element(tag),
    createElementNS: (_, tag) => new Element(tag),
    querySelectorAll: () => tabs,
  };
  const tabs = ['sequence', 'waterfall', 'details', 'unfinished'].map(name => {
    const tab = document.getElementById('tab-' + name);
    tab.setAttribute('aria-controls', name + '-view');
    return tab;
  });
  const context = vm.createContext({document});
  vm.runInContext(script, context, {timeout: 3000});
  const chains = vm.runInContext('chains', context);
  const completed = chains.filter(c => c.status !== 'open_at_stop');
  assert.equal(document.getElementById('openCount').textContent,
               String(chains.length - completed.length));
  if (!completed.length) assert.equal(document.getElementById('average').textContent, 'n/a');
  for (let i = 0; i < chains.length; i++) {
    vm.runInContext(`render(${i})`, context, {timeout: 3000});
    const text = document.getElementById('sequence').textContent;
    assert(text.length, 'empty sequence');
    if (chains[i].status === 'open_at_stop') {
      assert(text.includes('CAPTURE STOPPED'), 'cutoff is not a completion');
      assert(!text.includes('chain complete') && !text.includes('request complete') &&
             !text.includes('event complete'), 'open record rendered as completed');
      assert(!/TID 0\b/.test(text), 'unknown thread must not receive a lane');
      assert(document.getElementById('sequenceNote').textContent.includes('not proof'));
    }
  }
  // Click-to-inspect and tab switches must survive switching back to completed records.
  for (const row of document.getElementById('unfinished').children) if (row.onclick) row.onclick();
  for (const tab of tabs) tab.onclick();
  assert.equal(document.getElementById('unfinished-view').hidden, false);
  assert.equal(document.getElementById('sequence-view').hidden, true);
  console.log(`PASS rendering logic: ${path.basename(file)} (${chains.length} records)`);
}

const files = process.argv.slice(2).flatMap(input => fs.statSync(input).isDirectory()
  ? fs.readdirSync(input).filter(name => name.endsWith('.html')).map(name => path.join(input, name))
  : [input]);
assert(files.length, 'usage: node test/test_report_ui.js REPORT.html|DIRECTORY [...]');
files.forEach(testReport);
