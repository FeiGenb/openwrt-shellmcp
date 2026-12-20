'use strict';

// Approval queue page: operations stopped by a "confirm" rule wait here as
// approval-<id>.json files in /usr/share/mcp/acl/pending; approving one lets
// the AI retry the same tool call with "approval": "<id>".
// 审批队列页:被 confirm 规则拦下的操作停在这里,表现为 acl/pending 下的
// approval-<id>.json;批准后 AI 带 "approval": "<id>" 重试同一次调用即可放行。

'require view';
'require ui';
'require view.mcpd.common as common';

function approvalCard(rec, now) {
	const expired = rec.expired;
	let statusText;
	if (expired)
		statusText = _('expired');
	else if (rec.status == 'approved')
		statusText = _('approved, expires in %d s').format(Math.max(0, rec.expires_at - now));
	else
		statusText = rec.status;

	function row(label, value) {
		return E('tr', { class: 'tr' }, [
			E('td', { class: 'td', style: 'width: 30%;' }, label),
			E('td', { class: 'td' }, value)
		]);
	}

	const ttlInput = E('input', {
		type: 'number',
		class: 'cbi-input-text',
		min: 1,
		max: 3600,
		value: 300,
		style: 'width: 90px;'
	});

	const approveBtn = E('button', {
		class: 'btn cbi-button cbi-button-apply',
		click: function() {
			let ttl = parseInt(ttlInput.value, 10);
			if (isNaN(ttl) || ttl < 1)
				ttl = 300;
			approveBtn.disabled = true;
			common.callApprove({ id: rec.id, ttl: ttl }).then(function(res) {
				approveBtn.disabled = false;
				if (common.showResult(res, _('Approved %s').format(rec.id)))
					common.reloadPage();
			}).catch(function(err) {
				approveBtn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, _('Approve'));

	const denyBtn = E('button', {
		class: 'btn cbi-button cbi-button-remove',
		click: function() {
			ui.showModal(_('Deny approval request'), [
				E('p', {}, _('Deny %s? The AI call stays refused.').format(rec.id)),
				E('div', { class: 'right' }, [
					E('button', { class: 'btn', click: ui.hideModal }, _('Cancel')),
					' ',
					E('button', {
						class: 'btn cbi-button cbi-button-negative important',
						click: function() {
							ui.hideModal();
							denyBtn.disabled = true;
							common.callDeny({ id: rec.id }).then(function(res) {
								denyBtn.disabled = false;
								if (common.showResult(res, _('Denied %s').format(rec.id)))
									common.reloadPage();
							}).catch(function(err) {
								denyBtn.disabled = false;
								ui.addNotification(null, E('p', String(err)), 'error');
							});
						}
					}, _('Deny'))
				])
			]);
		}
	}, _('Deny'));

	const table = E('table', { class: 'table' }, [
		row(_('Tool'), rec.tool),
		row(_('ubus object'), rec.object),
		row(_('Method'), rec.method),
		row(_('Requester'), rec.requester || '-'),
		row(_('Created'), common.fmtTime(rec.created_at)),
		row(_('Expires'), rec.expires_at ? common.fmtTime(rec.expires_at) : '-'),
		row(_('Note'), rec.note || '-')
	]);

	return E('div', { class: 'cbi-section' }, [
		E('h4', { style: 'font-family: monospace;' }, rec.id + ' — ' + statusText),
		table,
		E('h5', {}, _('Arguments')),
		E('pre', { style: 'white-space: pre-wrap; word-break: break-word; max-height: 20em; overflow: auto;' },
			JSON.stringify(rec.arguments, null, 2)),
		E('div', { class: 'cbi-section' }, [
			E('label', {}, _('TTL (s)') + ' '),
			ttlInput,
			' ',
			approveBtn,
			' ',
			denyBtn
		])
	]);
}

return view.extend({
	load: function() {
		return common.callListApprovals();
	},

	render: function(data) {
		const page = E('div', { class: 'cbi-map' }, [
			E('h2', {}, _('MCPd approval queue')),
			E('div', { class: 'cbi-map-descr' },
				_('Tool calls stopped by a confirm rule wait here. Approving a request lets the AI retry the same call with the approval id as its "approval" argument.'))
		]);

		if (!data || data.error) {
			page.appendChild(E('div', { class: 'cbi-section' },
				E('p', { class: 'alert-message error' }, common.errorText(data))));
			return page;
		}

		if (!data.approvals.length) {
			page.appendChild(E('div', { class: 'cbi-section' },
				E('p', {}, _('No approval requests are waiting.'))));
			return page;
		}

		data.approvals.forEach(function(rec) {
			page.appendChild(approvalCard(rec, data.now));
		});

		return page;
	},

	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
