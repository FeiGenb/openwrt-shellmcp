/*
 * luci_module_contract_test.mjs - guard the LuCI module-factory contract
 *                                 守护 LuCI 模块工厂契约
 *
 * [Why / 为什么] LuCI's require loader calls Class.isSubclass() on whatever a
 * module factory returns; a plain object throws "factory yields invalid
 * constructor" at page load. That exact mistake shipped once in
 * view/mcpd/common.js and was only visible in the browser, so assert the
 * factory contract for every luci-app-mcpd JS module here.
 * LuCI 的 require 加载器会对每个模块工厂的返回值调用 Class.isSubclass();
 * 返回裸对象会在页面加载时抛 "factory yields invalid constructor"。这个错误
 * 曾经在 view/mcpd/common.js 里发布过一次,且只有浏览器里才看得到,因此在
 * 这里对 luci-app-mcpd 的每个 JS 模块断言工厂契约。
 *
 * [Usage / 用法] node tests/e2e/luci_module_contract_test.mjs
 */
import { readFileSync, readdirSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';
import vm from 'node:vm';

const HERE = dirname(fileURLToPath(import.meta.url));
const REPO = join(HERE, '..', '..');
const MODULE_DIR = join(REPO, 'luci-app-mcpd', 'htdocs', 'luci-static',
  'resources', 'view', 'mcpd');

let checks = 0;
let failures = 0;
function check(cond, label, detail = '') {
  checks++;
  if (cond) console.log(`  ok   ${label}`);
  else { failures++; console.log(`  FAIL ${label}${detail ? `  -- ${detail}` : ''}`); }
}

function makeClass(name) {
  class Base {
    static extend(props) {
      class Sub extends this {}
      Object.assign(Sub.prototype, props);
      return Sub;
    }
  }
  Object.defineProperty(Base, 'name', { value: name });
  return Base;
}

const Base = makeClass('baseclass');
const view = class view extends Base {};

// LuCI's check, copied from luci.js: typeof is function and prototype inherits.
function isSubclass(cls, parent) {
  return typeof cls === 'function' && cls.prototype instanceof parent;
}

const STUBS = {
  'baseclass': Base,
  'view': view,
  'rpc': { declare: () => async () => ({}) },
  'ui': {
    showModal() {}, hideModal() {}, addNotification() {}
  }
};

function runModule(file, commonClass) {
  const src = readFileSync(file, 'utf8');
  const bindings = [];
  const args = [];
  for (const m of src.matchAll(/^'require\s+([\w.]+)(?:\s+as\s+(\w+))?';/gm)) {
    const mod = m[1];
    const name = m[2] || mod;
    bindings.push(name);
    if (mod === 'view.mcpd.common') args.push(commonClass);
    else args.push(STUBS[mod] || {});
  }
  // Values referenced only inside handlers; never called at module load.
  const globals = {
    window: {}, document: {}, console,
    E: (tag, attrs, children) => ({ tag, attrs, children }),
    _: (s) => s,
    L: {}
  };
  const fn = vm.runInNewContext(
    `(function(${bindings.join(',')}) { ${src}\n})`,
    globals, { filename: file }
  );
  return fn(...args);
}

function main() {
  const files = readdirSync(MODULE_DIR).filter((f) => f.endsWith('.js')).sort();
  check(files.includes('common.js'), 'common.js exists');

  const commonFile = join(MODULE_DIR, 'common.js');
  const commonClass = runModule(commonFile, null);
  check(isSubclass(commonClass, Base),
    'common.js factory returns a baseclass subclass (not a plain object)',
    `got ${typeof commonClass}`);

  for (const file of files) {
    if (file === 'common.js') continue;
    const cls = runModule(join(MODULE_DIR, file), commonClass);
    check(isSubclass(cls, view), `${file} factory returns a view subclass`,
      `got ${typeof cls}`);
  }

  console.log(`\n${checks - failures}/${checks} LuCI module contract checks passed`);
  process.exit(failures ? 1 : 0);
}

main();
