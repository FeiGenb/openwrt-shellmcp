'use strict';

// Repository sync page: configure where ACL rule libraries and Hints
// libraries are downloaded from, preview the fetched rule files, and trigger
// the same mcp-sync command the periodic service runs.
// 仓库同步页面:配置 ACL 规则库与 Hints 库的下载地址,预览抓取到的规则文件,
// 并手动触发与定时服务相同的 mcp-sync 命令。

'require view';
'require ui';
'require view.mcpd.common as common';

function defaultNameFromUrl(url, kind) {
	let s = (url || '').replace(/\/+$/, '');
	s = s.replace(/\.git$/, '');
	const idx = s.lastIndexOf('/');
	if (idx >= 0 && idx + 1 < s.length)
		return s.slice(idx + 1);
	return kind == 'hints' ? 'openwrt-shellmcp-hints' : 'openwrt-shellmcp-acl';
}

function previewBlock(res) {
	if (!res || res.error)
		return E('pre', {
			style: 'white-space: pre-wrap; word-break: break-word;'
		}, common.errorText(res));

	const wrap = E('div', {
		style: 'max-height: 50vh; overflow: auto; border: 1px solid #ddd; padding: .75em; margin-top: .75em;'
	});
	if (!res.files || !res.files.length) {
		wrap.appendChild(E('p', {}, _('No rule files found in the repository.')));
		return wrap;
	}
	wrap.appendChild(E('p', {}, _('Fetched %d file(s):').format(res.files.length) +
		(res.truncated ? ' ' + _('(preview truncated)') : '')));
	res.files.forEach(function(f) {
		wrap.appendChild(E('h4', {
			style: 'font-family: monospace; margin: .75em 0 .25em;'
		}, f.file + (f.truncated ? ' ' + _('(truncated)') : '')));
		wrap.appendChild(E('pre', {
			style: 'white-space: pre-wrap; word-break: break-word; margin: 0;'
		}, f.content !== '' ? f.content : _('(empty file)')));
	});
	return wrap;
}

function showPreviewModal(title, res) {
	ui.showModal(title, [
		previewBlock(res),
		E('div', { class: 'right' }, [
			E('button', { class: 'btn', click: ui.hideModal }, _('Close'))
		])
	]);
}

function showRunResult(title, res) {
	let body;
	if (!res || res.error) {
		body = E('pre', {
			style: 'white-space: pre-wrap; word-break: break-word; max-height: 50vh; overflow: auto;'
		}, common.errorText(res));
	} else {
		body = E('pre', {
			style: 'white-space: pre-wrap; word-break: break-word; max-height: 50vh; overflow: auto;'
		}, (res.output && res.output !== '') ? res.output
			: (res.ok ? _('Sync completed.') : _('Sync failed.')));
	}
	ui.showModal(title, [
		body,
		E('div', { class: 'right' }, [
			E('button', {
				class: 'btn',
				click: function() {
					ui.hideModal();
					common.reloadPage();
				}
			}, _('Close'))
		])
	]);
}

function sourceRow(src, forms) {
	const previewBtn = E('button', {
		class: 'btn cbi-button',
		click: function() {
			previewBtn.disabled = true;
			common.callPreviewSyncSource({
				file: src.file,
				kind: '',
				name: '',
				url: '',
				sha256: '',
				token: ''
			}).then(function(res) {
				previewBtn.disabled = false;
				showPreviewModal(_('Preview fetched rule content'), res);
			}).catch(function(err) {
				previewBtn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, _('Fetch preview'));

	const syncBtn = E('button', {
		class: 'btn cbi-button cbi-button-apply',
		click: function() {
			syncBtn.disabled = true;
			common.callRunSync({ file: src.file }).then(function(res) {
				syncBtn.disabled = false;
				showRunResult(_('Sync result'), res);
			}).catch(function(err) {
				syncBtn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, _('Sync now'));

	const toggleBtn = E('button', {
		class: 'btn cbi-button',
		click: function() {
			toggleBtn.disabled = true;
			common.callSaveSyncSource({
				kind: src.kind,
				name: src.name,
				url: src.url,
				enabled: src.enabled ? 0 : 1,
				sha256: src.sha256,
				token: ''
			}).then(function(res) {
				toggleBtn.disabled = false;
				if (common.showResult(res, src.enabled ? _('Disabled automatic sync') : _('Enabled automatic sync')))
					common.reloadPage();
			}).catch(function(err) {
				toggleBtn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, src.enabled ? _('Disable auto sync') : _('Enable auto sync'));

	const loadBtn = E('button', {
		class: 'btn cbi-button',
		click: function() {
			const form = forms[src.kind];
			if (!form)
				return;
			form.nameInput.value = src.name;
			form.urlInput.value = src.url;
			form.shaInput.value = src.sha256 || '';
			form.tokenInput.value = '';
			form.enabledInput.checked = !!src.enabled;
			form.tokenInput.placeholder = src.token_set
				? _('Leave empty to keep the saved token')
				: _('Access token for private repositories (optional)');
			ui.addNotification(null, E('p', _('Loaded %s into the form above').format(src.name)), 'info');
		}
	}, _('Load into form'));

	const deleteBtn = E('button', {
		class: 'btn cbi-button cbi-button-remove',
		click: function() {
			ui.showModal(_('Delete sync source'), [
				E('p', {}, _('Delete sync source %s? Installed files are kept; only the download configuration and its token are removed.').format(src.name)),
				E('div', { class: 'right' }, [
					E('button', { class: 'btn', click: ui.hideModal }, _('Cancel')),
					' ',
					E('button', {
						class: 'btn cbi-button cbi-button-negative important',
						click: function() {
							ui.hideModal();
							deleteBtn.disabled = true;
							common.callDeleteSyncSource({ file: src.file }).then(function(res) {
								deleteBtn.disabled = false;
								if (common.showResult(res, _('Deleted sync source %s').format(src.file)))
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
		E('td', { class: 'td' }, src.kind == 'hints' ? _('Hints') : _('ACL')),
		E('td', { class: 'td' }, src.name),
		E('td', { class: 'td' }, src.url),
		E('td', { class: 'td' }, src.enabled ? _('enabled') : _('disabled')),
		E('td', { class: 'td' }, src.token_set ? _('configured') : _('none')),
		E('td', { class: 'td' }, [ previewBtn, ' ', syncBtn, ' ', toggleBtn, ' ', loadBtn, ' ', deleteBtn ])
	]);
}

function syncCard(kind, data, existing, forms) {
	const isHints = kind == 'hints';
	const defaultUrl = (data.defaults && data.defaults[kind]) || '';
	const defaultName = defaultNameFromUrl(defaultUrl, kind);
	const nameInput = E('input', {
		type: 'text',
		class: 'cbi-input-text',
		value: existing ? existing.name : defaultName
	});
	const urlInput = E('input', {
		type: 'text',
		class: 'cbi-input-text',
		style: 'width: 100%;',
		value: existing ? existing.url : defaultUrl
	});
	const shaInput = E('input', {
		type: 'text',
		class: 'cbi-input-text',
		style: 'width: 100%;',
		placeholder: _('Optional sha256 of the downloaded archive'),
		value: existing ? (existing.sha256 || '') : ''
	});
	const tokenInput = E('input', {
		type: 'password',
		class: 'cbi-input-text',
		style: 'width: 100%;',
		placeholder: existing && existing.token_set
			? _('Leave empty to keep the saved token')
			: _('Access token for private repositories (optional)'),
		value: ''
	});
	const enabledInput = E('input', {
		type: 'checkbox',
		checked: existing ? !!existing.enabled : true
	});
	forms[kind] = { nameInput, urlInput, shaInput, tokenInput, enabledInput };

	const previewArea = E('div', {});

	function values() {
		return {
			kind: kind,
			name: nameInput.value.trim(),
			url: urlInput.value.trim(),
			sha256: shaInput.value.trim(),
			token: tokenInput.value,
			enabled: enabledInput.checked ? 1 : 0
		};
	}

	function validate(v) {
		if (!v.name) {
			ui.addNotification(null, E('p', _('Enter a library name first')), 'error');
			return false;
		}
		if (!v.url) {
			ui.addNotification(null, E('p', _('Enter a repository URL first')), 'error');
			return false;
		}
		return true;
	}

	const previewBtn = E('button', {
		class: 'btn cbi-button',
		click: function() {
			const v = values();
			if (!validate(v))
				return;
			previewBtn.disabled = true;
			common.callPreviewSyncSource({
				file: '',
				kind: v.kind,
				name: v.name,
				url: v.url,
				sha256: v.sha256,
				token: v.token
			}).then(function(res) {
				previewBtn.disabled = false;
				while (previewArea.firstChild)
					previewArea.removeChild(previewArea.firstChild);
				previewArea.appendChild(previewBlock(res));
			}).catch(function(err) {
				previewBtn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, _('Fetch preview'));

	const saveBtn = E('button', {
		class: 'btn cbi-button cbi-button-apply',
		click: function() {
			const v = values();
			if (!validate(v))
				return;
			saveBtn.disabled = true;
			common.callSaveSyncSource(v).then(function(res) {
				saveBtn.disabled = false;
				if (common.showResult(res, _('Saved sync source %s').format(res.file || v.name)))
					common.reloadPage();
			}).catch(function(err) {
				saveBtn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, _('Save source'));

	const syncNowBtn = E('button', {
		class: 'btn cbi-button cbi-button-apply',
		click: function() {
			const v = values();
			if (!validate(v))
				return;
			syncNowBtn.disabled = true;
			common.callSaveSyncSource(v).then(function(res) {
				if (!res || res.error) {
					syncNowBtn.disabled = false;
					common.showResult(res, '');
					return;
				}
				return common.callRunSync({ file: res.file }).then(function(run) {
					syncNowBtn.disabled = false;
					showRunResult(_('Sync result'), run);
				});
			}).catch(function(err) {
				syncNowBtn.disabled = false;
				ui.addNotification(null, E('p', String(err)), 'error');
			});
		}
	}, _('Save and sync now'));

	const title = isHints ? _('Hints library') : _('ACL rule library');
	const desc = isHints
		? _('Repository providing extra hints. Hints only improve tool understanding; they never grant permissions.')
		: _('Repository providing ACL rule libraries. ACL rules are the sole authorization source and core deny rules still always win.');

	return E('div', { class: 'cbi-section' }, [
		E('h3', {}, title),
		E('p', { class: 'cbi-section-descr' }, desc),
		E('p', { class: 'cbi-section-descr' },
			_('Private repositories: use the repository page URL and provide a read-only access token. The URL is converted to the platform archive API (Forgejo/Gitea, GitHub, GitLab, Gitee; self-hosted github.* uses /api/v3 and gitlab.* uses /api/v4). Tokens are kept in root-only 0600 files; never put credentials in the URL.')),
		E('div', { class: 'cbi-value' }, [
			E('label', { class: 'cbi-value-title' }, _('Download URL')),
			E('div', { class: 'cbi-value-field' }, [
				urlInput,
				E('div', { class: 'cbi-value-description' },
					_('A repository page URL (Forgejo/Gitea, GitHub, GitLab, Gitee) or a direct archive (.tar.gz/.tgz/.tar/.zip) URL. Page URLs are converted to the platform archive API; a plain non-github/gitlab host defaults to the Forgejo/Gitea main-branch API.'))
			])
		]),
		E('div', { class: 'cbi-value' }, [
			E('label', { class: 'cbi-value-title' }, _('Library name')),
			E('div', { class: 'cbi-value-field' }, [
				nameInput,
				E('div', { class: 'cbi-value-description' },
					_('Installed under %s/auto/<name>/. Letters, digits, dots, underscores and dashes only.').format(isHints ? '/usr/share/mcp/hints' : '/usr/share/mcp/acl'))
			])
		]),
		E('div', { class: 'cbi-value' }, [
			E('label', { class: 'cbi-value-title' }, _('SHA256 (optional)')),
			E('div', { class: 'cbi-value-field' }, [ shaInput ])
		]),
		E('div', { class: 'cbi-value' }, [
			E('label', { class: 'cbi-value-title' }, _('Access token (optional)')),
			E('div', { class: 'cbi-value-field' }, [
				tokenInput,
				E('div', { class: 'cbi-value-description' },
					_('For private repositories: a read-only access token stored in a root-only 0600 file and sent in the Authorization header. Never shown again after saving.')),
				E('div', { class: 'cbi-value-description' },
					_('Create a read-only token in Forgejo/Gitea (Settings -> Applications -> Generate new token), GitHub (fine-grained token with Contents: read), GitLab (read_repository; sent as PRIVATE-TOKEN) or Gitee (projects read). Leave empty while editing to keep the saved token.'))
			])
		]),
		E('div', { class: 'cbi-value' }, [
			E('label', { class: 'cbi-value-title' }, _('Automatic sync')),
			E('div', { class: 'cbi-value-field' }, [
				E('label', {}, [ enabledInput, ' ', _('Automatically sync this source in the background') ])
			])
		]),
		E('div', { class: 'cbi-section' }, [ previewBtn, ' ', saveBtn, ' ', syncNowBtn ]),
		previewArea
	]);
}

return view.extend({
	load: function() {
		return common.callListSyncSources();
	},

	render: function(data) {
		const page = E('div', { class: 'cbi-map' }, [
			E('h2', {}, _('MCPd repository sync')),
			E('div', { class: 'cbi-map-descr' },
				_('Configure repositories for ACL rule libraries and Hints libraries. The mcp-sync service downloads, validates with mcpd --check-acl / --check-hints, installs the files and reloads mcpd.'))
		]);

		if (!data || data.error) {
			page.appendChild(E('div', { class: 'cbi-section' },
				E('p', { class: 'alert-message error' }, common.errorText(data))));
			return page;
		}

		page.appendChild(E('p', {},
			_('Background sync runs every %d seconds (SYNC_INTERVAL in /etc/mcpd/sync.conf). Private repositories use a read-only token saved in a 0600 file under /etc/mcpd/sync.d/.').format(data.interval || 21600)));

		const sources = data.sources || [];
		const forms = {};

		page.appendChild(syncCard('acl', data, sources.find(function(s) { return s.kind == 'acl'; }), forms));
		page.appendChild(syncCard('hints', data, sources.find(function(s) { return s.kind == 'hints'; }), forms));

		page.appendChild(E('h3', {}, _('Configured sync sources')));
		if (!sources.length) {
			page.appendChild(E('p', {}, _('No sync sources configured.')));
		} else {
			const table = E('table', { class: 'table' }, [
				E('tr', { class: 'tr' }, [
					E('th', { class: 'th' }, _('Type')),
					E('th', { class: 'th' }, _('Library')),
					E('th', { class: 'th' }, _('URL')),
					E('th', { class: 'th' }, _('Auto sync')),
					E('th', { class: 'th' }, _('Token')),
					E('th', { class: 'th' }, _('Actions'))
				])
			]);
			sources.forEach(function(src) {
				table.appendChild(sourceRow(src, forms));
			});
			page.appendChild(table);
		}

		return page;
	}
});
