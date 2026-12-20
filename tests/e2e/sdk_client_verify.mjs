/*
 * sdk_client_verify.mjs - drive mcpd with the OFFICIAL MCP SDK
 *
 * [Why this file exists / 为什么需要它]
 * Every other test in this repository uses a client we wrote ourselves, which
 * proves only that mcpd agrees with our own reading of the spec. This script
 * uses `@modelcontextprotocol/client` -- the official TypeScript SDK that other
 * AI clients build on -- so a pass here means an independent implementation
 * accepted our framing, handshake and tool results.
 * 本仓库其余测试用的都是我们自己写的客户端,那只证明 mcpd 与我们自己对规范的理解
 * 一致。本脚本用的是 `@modelcontextprotocol/client` —— 其他 AI 客户端所依赖的
 * 官方 TypeScript SDK —— 因此这里通过,意味着一个独立实现接受了我们的消息分帧、
 * 握手与工具结果。
 *
 * [Usage / 用法]
 *   node tests/e2e/sdk_client_verify.mjs                       # local host build
 *   node tests/e2e/sdk_client_verify.mjs --device              # via ssh + LXC
 *
 * The `--device` mode drives the real OpenWrt container, so it exercises real
 * ubus and uci rather than the development stubs.
 * `--device` 模式驱动真实 OpenWrt 容器,因此跑的是真实 ubus 与 uci,而不是替身。
 */
import { Client } from '@modelcontextprotocol/client';
import { StdioClientTransport } from '@modelcontextprotocol/client/stdio';

/*
 * Which device to drive. Two shapes are supported because they are genuinely
 * different: the LXC test base sits behind `pct exec`, while a real router is
 * reached directly over ssh.
 * 目标设备有两种形态,因为二者确实不同:LXC 测试底座在 `pct exec` 之后,
 * 而真实路由器直接 ssh 可达。
 */
const SSH_HOST = process.env.MCPD_SSH_HOST ?? 'openwrt';
// Extra ssh options, e.g. a ProxyJump hop when the device is only reachable on
// its LAN. Space-separated. 额外的 ssh 选项,例如设备只能经局域网到达时的跳板。
const SSH_OPTS = (process.env.MCPD_SSH_OPTS ?? '').split(' ').filter(Boolean);
const SSH_REMOTE = process.env.MCPD_SSH_REMOTE ?? '/usr/sbin/mcpd -f';
const SSH_CONFIG = process.env.MCPD_SSH_CONFIG;
const DEVICE_CMD = [
  ...(SSH_CONFIG ? ['-F', SSH_CONFIG] : []),
  ...SSH_OPTS,
  '-o', 'BatchMode=yes',
  '-o', 'ConnectTimeout=5',
  SSH_HOST,
  SSH_REMOTE,
];

let checks = 0;
let failures = 0;

function check(cond, label, detail = '') {
  checks++;
  if (cond) {
    console.log(`  ok   ${label}`);
  } else {
    failures++;
    console.log(`  FAIL ${label}${detail ? `  -- ${detail}` : ''}`);
  }
}

function eq(actual, expected, label) {
  check(actual === expected, label, `got ${JSON.stringify(actual)}, want ${JSON.stringify(expected)}`);
}

/** Tool results arrive as a content array; the text lives in the first item. */
function toolText(res) {
  if (!res || res.isError) return null;
  const item = (res.content || [])[0];
  return item?.type === 'text' ? item.text : null;
}

function parseToolJson(res) {
  const t = toolText(res);
  return t === null ? null : JSON.parse(t);
}

async function main() {
  const device = process.argv.includes('--device');
  const transport = device
    ? new StdioClientTransport({ command: 'ssh', args: DEVICE_CMD })
    : new StdioClientTransport({ command: './build/mcpd-host', args: ['-f'] });

  const client = new Client({ name: 'openwrt-mcp-sdk-verify', version: '1.0.0' });

  console.log(`== official MCP SDK vs mcpd (${device ? `device: ${SSH_HOST}` : 'host build'})`);
  await client.connect(transport);

  // ---------- handshake ----------
  const version = client.getNegotiatedProtocolVersion();
  check(typeof version === 'string' && version.length > 0,
    `protocol negotiated: ${version}`);
  const server = client.getServerVersion();
  eq(server?.name, 'mcpd', 'serverInfo.name reported by the SDK');
  const caps = client.getServerCapabilities() ?? {};
  for (const cap of ['tools', 'resources', 'prompts']) {
    check(cap in caps, `capability advertised: ${cap}`);
  }
  const instructions = client.getInstructions();
  check(typeof instructions === 'string' && instructions.length > 50,
    'server instructions delivered to the client');

  // ---------- tools ----------
  const { tools } = await client.listTools();
  const names = tools.map((t) => t.name).sort();
  eq(names.length, 12, 'tools/list returns exactly twelve tools');
  for (const want of ['mcp_propose_hint', 'mcp_propose_acl', 'ubus_call', 'ubus_describe', 'ubus_list',
                      'uci_get', 'uci_show', 'uci_set', 'uci_commit', 'uci_apply',
                      'uci_confirm', 'uci_revert']) {
    check(names.includes(want), `tool present: ${want}`);
  }
  check(tools.every((t) => t.inputSchema && typeof t.inputSchema === 'object'),
    'every tool ships a JSON Schema the SDK accepts');

  // ---------- call: ubus_list ----------
  const ubusList = parseToolJson(await client.callTool({ name: 'ubus_list', arguments: {} }));
  check(Array.isArray(ubusList?.objects), 'ubus_list returns an objects array');
  if (device) {
    check((ubusList?.objects?.length ?? 0) > 10,
      `ubus_list sees the real ubus bus (${ubusList?.objects?.length} objects)`);
    check(ubusList.hints && Object.keys(ubusList.hints).length > 0,
      'hints side-map is attached to ubus_list');
  }

  // ---------- call: ubus_describe on a real object ----------
  const target = (ubusList?.objects ?? []).find((o) => o.startsWith('network.interface.'))
    ?? ubusList?.objects?.[0];
  if (target) {
    const desc = parseToolJson(await client.callTool({
      name: 'ubus_describe', arguments: { object: target },
    }));
    check(desc && 'signature' in desc, `ubus_describe returns a signature for ${target}`);
  }

  // ---------- call: uci_get (real config) ----------
  const uci = parseToolJson(await client.callTool({
    name: 'uci_get', arguments: { key: 'network.lan.proto' },
  }));
  /* The actual value is device-specific (the LXC base is pinned to proto=none,
   * a real router is whatever it is), so assert non-emptiness and report it.
   * 具体值因设备而异(LXC 底座固定为 proto=none,真实路由器是它本来的值),
   * 因此只断言"读到非空值"并把它打印出来。 */
  check(typeof uci?.value === 'string' && uci.value.length > 0,
    `uci_get reads the real /etc/config value (network.lan.proto = ${JSON.stringify(uci?.value)})`);

  // ---------- ACL refusal must arrive as a tool error, never as success ----------
  const denied = await client.callTool({
    name: 'ubus_call', arguments: { object: 'system', method: 'reboot' },
  });
  eq(denied.isError, true, 'ACL-denied call is reported as isError, not as success');

  // ---------- resources ----------
  const { resources } = await client.listResources();
  check(resources.length >= 2, `resources/list returns ${resources.length} entries`);
  const read = await client.readResource({ uri: 'uci://config/network' });
  check((read?.contents?.length ?? 0) > 0, 'resources/read returns contents');
  const { resourceTemplates } = await client.listResourceTemplates();
  check(resourceTemplates.length >= 2,
    `resources/templates/list returns ${resourceTemplates.length} templates`);

  // ---------- prompts ----------
  const { prompts } = await client.listPrompts();
  eq(prompts.length, 3, 'prompts/list returns the three diagnose_* prompts');
  const prompt = await client.getPrompt({ name: 'diagnose_network' });
  check((prompt?.messages?.length ?? 0) > 0, 'prompts/get returns messages');

  // ---------- liveness ----------
  await client.ping();
  check(true, 'ping round-trips through the SDK');

  await client.close();

  console.log(`\n${checks - failures}/${checks} SDK checks passed`);
  return failures ? 1 : 0;
}

main()
  .then((rc) => process.exit(rc))
  .catch((err) => {
    console.error(`\nFATAL: ${err?.stack ?? err}`);
    process.exit(2);
  });
