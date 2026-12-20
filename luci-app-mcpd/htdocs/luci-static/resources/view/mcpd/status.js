'use strict';

// Status page: rule counts, parse health, pending approvals and hint/plugin
// counts, plus a manual reload button for the running mcpd.
// 状态页:规则条数、解析健康度、待批审批、hints/插件数量,以及手动重载按钮。

'require view';
'require ui';
'require view.mcpd.common as common';

return view.extend({
	load: function() {
		return common.callGetStatus();
	},

	render: function(data) {
		const section = E('div', { class: 'cbi-section' });

		if (!data || data.error) {
			section.appendChild(E('p', { class: 'alert-message error' }, common.errorText(data)));
			return section;
		}

		function row(label, value) {
			return E('tr', { class: 'tr' }, [
				E('td', { class: 'td', style: 'width: 35%;' }, label),
				E('td', { class: 'td' }, value)
			]);
		}

		section.appendChild(E('h2', {}, _('MCPd status')));

		const table = E('table', { class: 'table' }, [
			row(_('mcpd binary'), data.mcpd.present ? data.mcpd.path : _('missing')),
			row(_('Core rule files'), String(data.core.files)),
			row(_('Core rules'), String(data.core.rules)),
			row(_('Core malformed lines'), String(data.core.malformed)),
			row(_('Pending approvals'), String(data.pending)),
			row(_('Hints (core / auto)'), data.hints.core + ' / ' + data.hints.auto),
			row(_('Plugin tools'), String(data.plugins))
		]);
		section.appendChild(table);

		if (data.core.ok === false && data.core.error) {
			section.appendChild(E('div', { class: 'alert-message error' }, [
				E('p', {}, _('The core rule directory does not parse cleanly:')),
				E('pre', { style: 'white-space: pre-wrap;' }, data.core.error)
			]));
		}

		if (data.libraries && data.libraries.length) {
			section.appendChild(E('h3', {}, _('Rule libraries')));
			const libTable = E('table', { class: 'table' });
			libTable.appendChild(E('tr', { class: 'tr' }, [
				E('th', { class: 'th' }, _('Library')),
				E('th', { class: 'th' }, _('Files')),
				E('th', { class: 'th' }, _('Rules')),
				E('th', { class: 'th' }, _('Malformed')),
				E('th', { class: 'th' }, _('State'))
			]));
			data.libraries.forEach(function(lib) {
				libTable.appendChild(E('tr', { class: 'tr' }, [
					E('td', { class: 'td' }, lib.name),
					E('td', { class: 'td' }, String(lib.files)),
					E('td', { class: 'td' }, String(lib.rules)),
					E('td', { class: 'td' }, String(lib.malformed)),
					E('td', { class: 'td' }, lib.ok ? _('OK') : _('Malformed'))
				]));
			});
			section.appendChild(libTable);
		}

		const reloadBtn = E('button', {
			class: 'btn cbi-button cbi-button-apply',
			click: function() {
				reloadBtn.disabled = true;
				common.callReload().then(function(res) {
					reloadBtn.disabled = false;
					common.showResult(res,
						res && res.reloaded ? _('mcpd reloaded') : _('Reload signalled; mcpd is not running'));
				}).catch(function(err) {
					reloadBtn.disabled = false;
					ui.addNotification(null, E('p', String(err)), 'error');
				});
			}
		}, _('Reload mcpd'));

		section.appendChild(E('div', { class: 'cbi-section' }, [ reloadBtn ]));

		return section;
	},

	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
