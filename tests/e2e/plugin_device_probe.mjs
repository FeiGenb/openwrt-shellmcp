/*
 * plugin_device_probe.mjs - plugin-declared tools against a real device
 *                            在真实设备上验证插件声明的工具
 *
 * [Why / 为什么] The host e2e proves dispatch and ACL through stubs; this
 * drives real ubus through a plugin-declared tool, so the path
 * /usr/share/mcp/plugins -> mcpd -> ubus is exercised end to end.
 * host e2e 用替身验证了分发与 ACL;这里用插件声明的工具走真实 ubus,
 * 因此 /usr/share/mcp/plugins -> mcpd -> ubus 这条路径被端到端跑通。
 *
 * [Usage / 用法] MCPD_SSH_HOST=openwrt node tests/e2e/plugin_device_probe.mjs
 */
import { Client } from '@modelcontextprotocol/client';
import { StdioClientTransport } from '@modelcontextprotocol/client/stdio';

const SSH_HOST = process.env.MCPD_SSH_HOST ?? 'openwrt';
// Same convention as sdk_client_verify.mjs so a router reachable only through
// a non-standard port / key can be probed too.
// 与 sdk_client_verify.mjs 相同的约定:改 SSH 端口/密钥的细粒度设备也能被探测。
const SSH_OPTS = (process.env.MCPD_SSH_OPTS ?? '').split(' ').filter(Boolean);
const SSH_REMOTE = process.env.MCPD_SSH_REMOTE ?? '/usr/sbin/mcpd -f';
const SSH_CONFIG = process.env.MCPD_SSH_CONFIG;
const DEVICE_CMD = [...(SSH_CONFIG ? ['-F', SSH_CONFIG] : []), ...SSH_OPTS, '-o', 'BatchMode=yes',
  '-o', 'ConnectTimeout=5', SSH_HOST, SSH_REMOTE];

let checks = 0, failures = 0;
function check(cond, label, detail = '') {
  checks++;
  if (cond) console.log(`  ok   ${label}`);
  else { failures++; console.log(`  FAIL ${label}${detail ? `  -- ${detail}` : ''}`); }
}

async function main() {
  const transport = new StdioClientTransport({ command: 'ssh', args: DEVICE_CMD });
  const client = new Client({ name: 'plugin-device-probe', version: '1.0.0' });
  await client.connect(transport);

  const tools = (await client.listTools()).tools.map((t) => t.name);
  check(tools.includes('testdemo.info'), 'plugin tool listed on device');
  check(tools.includes('ubus_call'), 'generic ubus_call still listed (soft precedence)');
  check(tools.includes('uci_get'), 'generic uci_get still listed');

  const res = await client.callTool({ name: 'testdemo.info', arguments: {} });
  check(res.isError !== true, 'plugin tool call: not an error');
  const text = (res.content || [])[0]?.text ?? '';
  let payload = {};
  try { payload = JSON.parse(text); } catch { /* leave empty */ }
  check(typeof payload.uptime !== 'undefined' || typeof payload.load !== 'undefined'
        || Object.keys(payload).length > 0,
        'plugin tool returns real ubus system info', text.slice(0, 120));

  await client.close();
  console.log(`\n${checks - failures}/${checks} plugin-device checks passed`);
  process.exit(failures ? 1 : 0);
}

main().catch((e) => { console.error(e); process.exit(1); });
