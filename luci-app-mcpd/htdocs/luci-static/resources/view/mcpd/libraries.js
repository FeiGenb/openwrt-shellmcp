'use strict';

// Rule library management: list, create, delete, export and import libraries
// under /usr/share/mcp/acl/auto/<name>/. Import is a human action on purpose
// (the AI can only propose hints/ACL drafts, never install a library).
// 规则库管理:/usr/share/mcp/acl/auto/<name>/ 下的库可列出/新建/删除/导出/导入。
// 导入刻意只由人操作(AI 只能提议 hints/ACL 草稿,不能自行安装规则库)。

'require view';
'require ui';
'require view.mcpd.common as common';

function libraryRow(lib) {
	const exportBtn = E('button', {
		class: 'btn cbi-button',
		click: function() {
			exportBtn.disabled = true;
			common.callExportLibrary({ name: lib.name }).then(function(res) {
				exportBtn.disabled = false;
				if (!res || res.error) {
					common.showResult(res, '');
					return;
				}
				const bundle = { name: res.name, files: res.files };
				common.downloadJson(res.name + '.json', JSON.stringify(bundle, null, 2) + '\n');
				ui.addNotification(null, E('p', _('Exported %s').format(res.name)), 'info');
			}).catch(function(err) {
				exportBtn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, _('Export JSON'));

	const deleteBtn = E('button', {
		class: 'btn cbi-button cbi-button-remove',
		click: function() {
			ui.showModal(_('Delete rule library'), [
				E('p', {}, _('Delete library %s and all of its rule files?').format(lib.name)),
				E('div', { class: 'right' }, [
					E('button', { class: 'btn', click: ui.hideModal }, _('Cancel')),
					' ',
					E('button', {
						class: 'btn cbi-button cbi-button-negative important',
						click: function() {
							ui.hideModal();
							deleteBtn.disabled = true;
							common.callDeleteLibrary({ name: lib.name }).then(function(res) {
								deleteBtn.disabled = false;
								if (common.showResult(res, _('Deleted library %s').format(lib.name)))
									common.reloadPage();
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

	return E('tr', { class: 'tr' }, [
		E('td', { class: 'td' }, lib.name),
		E('td', { class: 'td' }, String(lib.files.length)),
		E('td', { class: 'td' }, lib.files.length
			? lib.files.map(function(f) { return f.file; }).join(', ')
			: _('(empty)')),
		E('td', { class: 'td' }, [ exportBtn, ' ', deleteBtn ])
	]);
}

// Loading-order editor: primary libraries are tried first (in order), then
// fallback libraries. Unlisted libraries are ignored while libraries.conf
// exists. 加载顺序编辑器:先按顺序试 primary 库,再试 fallback 库;存在
// libraries.conf 时未列出的库会被忽略。
function orderEditor(ord, allLibs) {
	const state = {
		primary: (ord.primary || []).slice(),
		fallback: (ord.fallback || []).slice(),
		exists: !!ord.manifest
	};
	const container = E('div', {});

	function isListed(name) {
		return state.primary.indexOf(name) >= 0 || state.fallback.indexOf(name) >= 0;
	}

	function unlisted() {
		return allLibs.filter(function(n) { return !isListed(n); });
	}

	function move(list, i, delta) {
		const j = i + delta;
		if (j < 0 || j >= list.length)
			return;
		const t = list[i];
		list[i] = list[j];
		list[j] = t;
	}

	function render() {
		while (container.firstChild)
			container.removeChild(container.firstChild);
		container.appendChild(E('p', {}, state.exists
			? _('libraries.conf is active: only the libraries listed below are loaded, in this order. Primary libraries are tried before fallback libraries; the first match in the auto layer wins.')
			: _('No libraries.conf: all installed libraries are loaded in name order. Saving an order below creates libraries.conf.')));

		function listTable(title, list, mode) {
			const other = mode === 'primary' ? 'fallback' : 'primary';
			const rows = list.length ? list.map(function(name, i) {
				return E('tr', { class: 'tr' }, [
					E('td', { class: 'td' }, String(i + 1)),
					E('td', { class: 'td' }, name),
					E('td', { class: 'td' }, [
						E('button', { class: 'btn cbi-button', click: function() { move(list, i, -1); render(); } }, '↑'),
						' ',
						E('button', { class: 'btn cbi-button', click: function() { move(list, i, 1); render(); } }, '↓'),
						' ',
						E('button', { class: 'btn cbi-button', click: function() { list.splice(i, 1); state[other].push(name); render(); } }, mode === 'primary' ? _('To fallback') : _('To primary')),
						' ',
						E('button', { class: 'btn cbi-button cbi-button-remove', click: function() { list.splice(i, 1); render(); } }, _('Remove'))
					])
				]);
			}) : [ E('tr', { class: 'tr' }, [ E('td', { class: 'td', colspan: 3 }, _('(none)')) ]) ];
			return E('div', { class: 'cbi-section' }, [
				E('h4', {}, title),
				E('table', { class: 'table' }, [
					E('tr', { class: 'tr' }, [
						E('th', { class: 'th' }, '#'),
						E('th', { class: 'th' }, _('Library')),
						E('th', { class: 'th' }, _('Actions'))
					])
				].concat(rows))
			]);
		}

		container.appendChild(listTable(_('Primary libraries (tried first)'), state.primary, 'primary'));
		container.appendChild(listTable(_('Fallback libraries (tried after primary)'), state.fallback, 'fallback'));

		const un = unlisted();
		if (un.length) {
			const rows = un.map(function(name) {
				return E('tr', { class: 'tr' }, [
					E('td', { class: 'td' }, name),
					E('td', { class: 'td' }, [
						E('button', { class: 'btn cbi-button', click: function() { state.primary.push(name); render(); } }, _('Add to primary')),
						' ',
						E('button', { class: 'btn cbi-button', click: function() { state.fallback.push(name); render(); } }, _('Add to fallback'))
					])
				]);
			});
			container.appendChild(E('div', { class: 'cbi-section' }, [
				E('h4', {}, _('Unlisted libraries')),
				E('p', {}, _('These libraries are ignored while libraries.conf exists.')),
				E('table', { class: 'table' }, [
					E('tr', { class: 'tr' }, [
						E('th', { class: 'th' }, _('Library')),
						E('th', { class: 'th' }, _('Actions'))
					])
				].concat(rows))
			]));
		}

		const saveBtn = E('button', {
			class: 'btn cbi-button cbi-button-apply',
			click: function() {
				saveBtn.disabled = true;
				common.callSetLibraryOrder({
					order: JSON.stringify({ primary: state.primary, fallback: state.fallback })
				}).then(function(res) {
					saveBtn.disabled = false;
					if (common.showResult(res, _('Saved library order')))
						common.reloadPage();
				}).catch(function(err) {
					saveBtn.disabled = false;
					ui.addNotification(null, E('p', String(err)), 'error');
				});
			}
		}, _('Save order'));
		const legacyBtn = E('button', {
			class: 'btn cbi-button',
			click: function() {
				legacyBtn.disabled = true;
				common.callSetLibraryOrder({ order: '' }).then(function(res) {
					legacyBtn.disabled = false;
					if (common.showResult(res, _('Removed libraries.conf; legacy name order is active')))
						common.reloadPage();
				}).catch(function(err) {
					legacyBtn.disabled = false;
					ui.addNotification(null, E('p', String(err)), 'error');
				});
			}
		}, _('Use legacy name order'));
		container.appendChild(E('div', { class: 'cbi-section' }, [ saveBtn, ' ', legacyBtn ]));
	}

	render();
	return container;
}

return view.extend({
	load: function() {
		return Promise.all([ common.callListRules(), common.callGetLibraryOrder() ]);
	},

	render: function(data) {
		const rules = data ? data[0] : null;
		const order = data ? data[1] : null;
		const page = E('div', { class: 'cbi-map' }, [
			E('h2', {}, _('MCPd rule libraries')),
			E('div', { class: 'cbi-map-descr' },
				_('Rule libraries live under /usr/share/mcp/acl/auto/<name>/ and are loaded after the core rules. Core deny rules always win over any library.'))
		]);

		if (!rules || rules.error) {
			page.appendChild(E('div', { class: 'cbi-section' },
				E('p', { class: 'alert-message error' }, common.errorText(rules))));
			return page;
		}

		page.appendChild(E('h3', {}, _('Installed libraries')));
		if (!rules.libraries.length) {
			page.appendChild(E('p', {}, _('No rule libraries installed.')));
		} else {
			const table = E('table', { class: 'table' }, [
				E('tr', { class: 'tr' }, [
					E('th', { class: 'th' }, _('Library')),
					E('th', { class: 'th' }, _('Files')),
					E('th', { class: 'th' }, _('File names')),
					E('th', { class: 'th' }, _('Actions'))
				])
			]);
			rules.libraries.forEach(function(lib) {
				table.appendChild(libraryRow(lib));
			});
			page.appendChild(table);
		}

		const allLibs = rules.libraries.map(function(lib) { return lib.name; });
		const ord = (order && !order.error) ? order : { manifest: false, primary: [], fallback: [] };
		page.appendChild(E('h3', {}, _('Loading order')));
		page.appendChild(orderEditor(ord, allLibs));

		// Create new library
		const nameInput = E('input', {
			type: 'text',
			class: 'cbi-input-text',
			placeholder: 'my-library'
		});
		const createBtn = E('button', {
			class: 'btn cbi-button cbi-button-add',
			click: function() {
				const name = nameInput.value.trim();
				if (!name) {
					ui.addNotification(null, E('p', _('Enter a library name first')), 'error');
					return;
				}
				createBtn.disabled = true;
				common.callCreateLibrary({ name: name }).then(function(res) {
					createBtn.disabled = false;
					if (common.showResult(res, _('Created library %s').format(name)))
						common.reloadPage();
				}).catch(function(err) {
					createBtn.disabled = false;
					ui.addNotification(null, E('p', String(err)), 'error');
				});
			}
		}, _('Create library'));

		page.appendChild(E('h3', {}, _('Create a library')));
		page.appendChild(E('div', { class: 'cbi-section' }, [ nameInput, ' ', createBtn ]));

		// Import a bundle
		const bundleArea = E('textarea', {
			class: 'cbi-input-textarea',
			rows: 6,
			style: 'width: 100%; font-family: monospace; white-space: pre;',
			placeholder: '{ "name": "my-library", "files": { "10-rules.acl": "read network.interface.* status\\n" } }'
		});
		const fileInput = E('input', {
			type: 'file',
			accept: '.json,application/json',
			change: function(ev) {
				const f = ev.target.files && ev.target.files[0];
				if (!f)
					return;
				const reader = new FileReader();
				reader.onload = function() {
					bundleArea.value = String(reader.result);
				};
				reader.readAsText(f);
			}
		});
		const importBtn = E('button', {
			class: 'btn cbi-button cbi-button-add',
			click: function() {
				const text = bundleArea.value;
				if (!text.trim()) {
					ui.addNotification(null, E('p', _('Choose a bundle file or paste its JSON first')), 'error');
					return;
				}
				importBtn.disabled = true;
				common.callImportLibrary({ bundle: text }).then(function(res) {
					importBtn.disabled = false;
					if (common.showResult(res, _('Imported %s').format(res && res.name ? res.name : '')))
						common.reloadPage();
				}).catch(function(err) {
					importBtn.disabled = false;
					ui.addNotification(null, E('p', String(err)), 'error');
				});
			}
		}, _('Import library'));

		page.appendChild(E('h3', {}, _('Import a library bundle')));
		page.appendChild(E('div', { class: 'cbi-section' }, [
			E('p', {}, _('Bundle format: a JSON object with a library name and a files map:') +
				' { "name": "...", "files": { "file.acl": "...content..." } }'),
			E('p', {}, [ fileInput ]),
			bundleArea,
			E('div', { class: 'cbi-section' }, [ importBtn ])
		]));

		return page;
	},

	handleSave: null,
	handleSaveApply: null,
	handleReset: null
});
