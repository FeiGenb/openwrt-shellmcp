'use strict';

// Shared RPC declarations and small UI helpers for the luci-app-mcpd views.
// luci-app-mcpd 各视图共享的 RPC 声明与 UI 小工具。

'require rpc';
'require ui';
'require baseclass';

const callGetStatus = rpc.declare({
	object: 'luci.mcpd',
	method: 'get_status'
});

const callListRules = rpc.declare({
	object: 'luci.mcpd',
	method: 'list_rules'
});

const callSaveRuleFile = rpc.declare({
	object: 'luci.mcpd',
	method: 'save_rule_file',
	params: { scope: '', library: '', file: '', content: '' }
});

const callDeleteRuleFile = rpc.declare({
	object: 'luci.mcpd',
	method: 'delete_rule_file',
	params: { scope: '', library: '', file: '' }
});

const callCreateLibrary = rpc.declare({
	object: 'luci.mcpd',
	method: 'create_library',
	params: { name: '' }
});

const callDeleteLibrary = rpc.declare({
	object: 'luci.mcpd',
	method: 'delete_library',
	params: { name: '' }
});

const callImportLibrary = rpc.declare({
	object: 'luci.mcpd',
	method: 'import_library',
	params: { bundle: '' }
});

const callExportLibrary = rpc.declare({
	object: 'luci.mcpd',
	method: 'export_library',
	params: { name: '' }
});

const callGetLibraryOrder = rpc.declare({
	object: 'luci.mcpd',
	method: 'get_library_order'
});

const callSetLibraryOrder = rpc.declare({
	object: 'luci.mcpd',
	method: 'set_library_order',
	params: { order: '' }
});

const callListApprovals = rpc.declare({
	object: 'luci.mcpd',
	method: 'list_approvals'
});

const callApprove = rpc.declare({
	object: 'luci.mcpd',
	method: 'approve',
	params: { id: '', ttl: 0 }
});

const callDeny = rpc.declare({
	object: 'luci.mcpd',
	method: 'deny',
	params: { id: '' }
});

const callReload = rpc.declare({
	object: 'luci.mcpd',
	method: 'reload'
});

const callListSyncSources = rpc.declare({
	object: 'luci.mcpd',
	method: 'list_sync_sources'
});

const callSaveSyncSource = rpc.declare({
	object: 'luci.mcpd',
	method: 'save_sync_source',
	params: { kind: '', name: '', url: '', enabled: 0, sha256: '', token: '' }
});

const callDeleteSyncSource = rpc.declare({
	object: 'luci.mcpd',
	method: 'delete_sync_source',
	params: { file: '' }
});

const callPreviewSyncSource = rpc.declare({
	object: 'luci.mcpd',
	method: 'preview_sync_source',
	params: { file: '', kind: '', name: '', url: '', sha256: '', token: '' }
});

const callRunSync = rpc.declare({
	object: 'luci.mcpd',
	method: 'run_sync',
	params: { file: '' }
});

function fmtTime(t) {
	if (!t)
		return '-';
	return new Date(t * 1000).toLocaleString();
}

function errorText(res) {
	if (!res)
		return _('No response from rpcd');
	if (res.error)
		return res.detail ? res.detail : res.error;
	return _('Unknown error');
}

// [用法] 统一处理后端返回值:成功弹一条 info 通知并返回 true;失败弹模态框
// 显示完整 detail(可能多行的 --check-acl 诊断)并返回 false。
function showResult(res, okMsg) {
	if (!res || res.error) {
		ui.showModal(_('Operation failed'), [
			E('pre', {
				style: 'white-space: pre-wrap; word-break: break-word; max-height: 50vh; overflow: auto;'
			}, errorText(res)),
			E('div', { class: 'right' }, [
				E('button', { class: 'btn', click: ui.hideModal }, _('Close'))
			])
		]);
		return false;
	}
	ui.addNotification(null, E('p', okMsg), 'info');
	return true;
}

function reloadPage() {
	window.setTimeout(function() {
		window.location.reload();
	}, 400);
}

function downloadJson(filename, text) {
	const blob = new Blob([ text ], { type: 'application/json' });
	const url = URL.createObjectURL(blob);
	const a = document.createElement('a');

	a.href = url;
	a.download = filename;
	document.body.appendChild(a);
	a.click();
	document.body.removeChild(a);
	window.setTimeout(function() {
		URL.revokeObjectURL(url);
	}, 1000);
}

// [约束] LuCI 的 require 加载器会对每个模块工厂返回值做 Class.isSubclass
// 检查(见 luci.js "factory yields invalid constructor"),所以共享模块必须
// 返回 baseclass.extend(...) 的类,而不是裸对象字面量。
// The LuCI require loader rejects module factories that do not return a
// Class subclass; shared helpers must be returned via baseclass.extend().
return baseclass.extend({
	callGetStatus,
	callListRules,
	callSaveRuleFile,
	callDeleteRuleFile,
	callCreateLibrary,
	callDeleteLibrary,
	callImportLibrary,
	callExportLibrary,
	callGetLibraryOrder,
	callSetLibraryOrder,
	callListApprovals,
	callApprove,
	callDeny,
	callReload,
	callListSyncSources,
	callSaveSyncSource,
	callDeleteSyncSource,
	callPreviewSyncSource,
	callRunSync,
	fmtTime,
	errorText,
	showResult,
	reloadPage,
	downloadJson
});
