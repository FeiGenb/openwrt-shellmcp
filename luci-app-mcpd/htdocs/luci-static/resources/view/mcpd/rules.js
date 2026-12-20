'use strict';

// Rule file editor: one textarea per rule file, with a two-step save path
// (the backend validates the candidate with "mcpd --check-acl" before the
// live file is replaced) and delete confirmations.
// 规则文件编辑器:每个文件一个 textarea;保存前由后端用 mcpd --check-acl 校验
// 候选内容,通过后才替换线上文件;删除带确认。

'require view';
'require ui';
'require view.mcpd.common as common';

function ruleBlock(scope, library, entry) {
	const textarea = E('textarea', {
		class: 'cbi-input-textarea',
		style: 'width: 100%; min-height: 7em; font-family: monospace; white-space: pre;',
		rows: 6,
		spellcheck: 'false'
	}, entry.content);

	const saveBtn = E('button', {
		class: 'btn cbi-button cbi-button-apply',
		click: function() {
			saveBtn.disabled = true;
			common.callSaveRuleFile({
				scope: scope,
				library: library,
				file: entry.file,
				content: textarea.value
			}).then(function(res) {
				saveBtn.disabled = false;
				common.showResult(res, _('Saved %s').format(entry.file));
			}).catch(function(err) {
				saveBtn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, _('Save'));

	const deleteBtn = E('button', {
		class: 'btn cbi-button cbi-button-remove',
		click: function() {
			ui.showModal(_('Delete rule file'), [
				E('p', {}, _('Delete %s?').format(entry.file)),
				E('div', { class: 'right' }, [
					E('button', { class: 'btn', click: ui.hideModal }, _('Cancel')),
					' ',
					E('button', {
						class: 'btn cbi-button cbi-button-negative important',
						click: function() {
							ui.hideModal();
							deleteBtn.disabled = true;
							common.callDeleteRuleFile({
								scope: scope,
								library: library,
								file: entry.file
							}).then(function(res) {
								deleteBtn.disabled = false;
								if (common.showResult(res, _('Deleted %s').format(entry.file))) {
									block.parentNode.removeChild(block);
									common.reloadPage();
								}
							}).catch(function(err) {
								deleteBtn.disabled = false;
								ui.addNotification(null, E('p', String(err)), 'error');
							});
						}
					}, _('Delete'))
				])
			]);
		}
	}, _('Delete'));

	const block = E('div', { class: 'cbi-section' }, [
		E('h4', { style: 'font-family: monospace;' },
			(scope == 'core' ? 'core/' : ('library ' + library + '/')) + entry.file),
		textarea,
		E('div', { class: 'cbi-section' }, [ saveBtn, ' ', deleteBtn ])
	]);

	return block;
}

function newFileRow(library) {
	const input = E('input', {
		type: 'text',
		class: 'cbi-input-text',
		placeholder: 'new-file.acl',
		style: 'width: 220px;'
	});

	const btn = E('button', {
		class: 'btn cbi-button cbi-button-add',
		click: function() {
			const name = input.value.trim();
			if (!name) {
				ui.addNotification(null, E('p', _('Enter a file name first')), 'error');
				return;
			}
			btn.disabled = true;
			common.callSaveRuleFile({
				scope: 'library',
				library: library,
				file: name,
				content: ''
			}).then(function(res) {
				btn.disabled = false;
				if (common.showResult(res, _('Created %s').format(name)))
					common.reloadPage();
			}).catch(function(err) {
				btn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, _('Create file'));

	return E('div', { class: 'cbi-section' }, [ input, ' ', btn ]);
}

return view.extend({
	load: function() {
		return common.callListRules();
	},

	render: function(data) {
		const page = E('div', { class: 'cbi-map' }, [
			E('h2', {}, _('MCPd rule files')),
			E('div', { class: 'cbi-map-descr' },
				_('One rule per line: access object-glob method-glob [confirm]. Rules are layered by directory; inside a layer the first match wins, and core deny rules cannot be overridden by rule libraries.'))
		]);

		if (!data || data.error) {
			page.appendChild(E('div', { class: 'cbi-section' },
				E('p', { class: 'alert-message error' }, common.errorText(data))));
			return page;
		}

		page.appendChild(E('h3', {}, _('Core rules')));
		if (!data.core.length)
			page.appendChild(E('p', {}, _('No core rule files found.')));
		data.core.forEach(function(entry) {
			page.appendChild(ruleBlock('core', '', entry));
		});

		if (data.libraries.length)
			page.appendChild(E('h3', {}, _('Rule libraries')));

		data.libraries.forEach(function(lib) {
			page.appendChild(E('h4', {}, _('Library %s').format(lib.name)));
			if (!lib.files.length)
				page.appendChild(E('p', {}, _('This library has no rule files yet.')));
			lib.files.forEach(function(entry) {
				page.appendChild(ruleBlock('library', lib.name, entry));
			});
			page.appendChild(newFileRow(lib.name));
		});

		return page;
	},

	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
