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
  before(...children) { this.previous = children; }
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
    querySelector: selector => document.getElementById(selector),
  };
  const hasBlame = html.includes('id="tab-blame"');
  const viewNames = ['sequence', 'waterfall', 'details', 'unfinished'];
  if (hasBlame) viewNames.push('blame');
  const tabs = viewNames.map(name => {
    const tab = document.getElementById('tab-' + name);
    tab.setAttribute('aria-controls', name + '-view');
    return tab;
  });
  const context = vm.createContext({document});
  vm.runInContext(script, context, {timeout: 3000});
  const flight = vm.runInContext('typeof flightRecorder === "undefined" ? null : flightRecorder', context);
  if (flight) {
    const banner = document.getElementById('.toolbar').previous[0].textContent;
    assert(banner.includes('Flight recorder'));
    assert(!banner.includes('undefined') && !banner.includes('NaN'));
    if (flight.age_evidence) {
      assert(banner.includes('unfinished age triggered'));
      assert(banner.includes(flight.age_evidence.key));
      assert(banner.includes('not proof of a hang or an open-at-stop record'));
    }
  }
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
      if (chains[i].state === 7) {
        assert(text.includes('CQE ') && text.includes('NOT OBSERVED'));
        assert(text.includes('thread unavailable'));
        assert(!text.includes('final CQE NOT OBSERVED'), 'CQE is already complete');
        assert(chains[i].hops.every(h => h.work_ns === 0), 'pending dispatch is not kernel work');
      }
    }
  }
  // Click-to-inspect and tab switches must survive switching back to completed records.
  for (const row of document.getElementById('unfinished').children) if (row.onclick) row.onclick();
  for (const tab of tabs) tab.onclick();
  assert.equal(document.getElementById(viewNames.at(-1) + '-view').hidden, false);
  assert.equal(document.getElementById('sequence-view').hidden, true);
  if (hasBlame) assert(document.getElementById('blame-content').textContent.length);
  const blame = hasBlame ? vm.runInContext('blameReport', context) : null;
  if (blame && blame.incident) {
    const text = document.getElementById('blame-content').textContent;
    assert(text.includes('Incident window and stop-time snapshot'));
    assert(text.includes('lower bounds, not completed calls'));
    assert(!text.includes('Capture-wide:'));
    for (const c of blame.callbacks) {
      if (c.state === 'return_pending') assert.equal(c.end_ns, '0');
      if (c.state === 'entry_pending') assert.equal(c.start_ns, '0');
    }
  }
  if (blame && blame.affected_callbacks) {
    const select = document.getElementById('blame-content').children
      .find(n => n.tag === 'label').children.find(n => n.tag === 'select');
    for (const option of select.children) {
      select.value = option.value;
      select.onchange();
      const text = document.getElementById('blame-content').textContent;
      assert(text.includes('Evidence: ready +'));
      if (blame.version >= 2) {
        assert(text.includes('Inspect function, thread and timestamps'));
        assert(text.includes('remains unexplained'));
      }
      assert(!text.includes('NaN') && !text.includes('undefined'));
    }
  }
  console.log(`PASS rendering logic: ${path.basename(file)} (${chains.length} records)`);
}

const files = process.argv.slice(2).flatMap(input => fs.statSync(input).isDirectory()
  ? fs.readdirSync(input).filter(name => name.endsWith('.html')).map(name => path.join(input, name))
  : [input]);
assert(files.length, 'usage: node test/test_report_ui.js REPORT.html|DIRECTORY [...]');
files.forEach(testReport);
