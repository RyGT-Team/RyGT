import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import urllib.error


spec = importlib.util.spec_from_file_location('registry_ci', Path(__file__).resolve().parents[1] / 'github-registry' / 'registry_ci.py')
registry = importlib.util.module_from_spec(spec)
spec.loader.exec_module(registry)
SOURCE = 'a' * 40
RENDERER = 'b' * 40
OTHER = 'c' * 40
REPOSITORY = 'https://github.com/RyGT-Team/shadGT.git'


def response(value):
    return io.BytesIO(json.dumps(value).encode())


def policy(commit='HEAD', repository=REPOSITORY, branch='ryty-gpu'):
    return {'repository': repository, 'branch': branch, 'commit': commit}


class IsolatedWorkflowFiles(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.workflow_folder = Path(temporary.name)
        self.summary = self.workflow_folder / 'summary'
        self.workflow_output = self.workflow_folder / 'output'
        environment = patch.dict(os.environ, {
            'GITHUB_STEP_SUMMARY': str(self.summary), 'GITHUB_OUTPUT': str(self.workflow_output),
            'SOURCE_OVERRIDE_SHA': '', 'RENDERER_OVERRIDE_SHA': '', 'FORCE_BUILD': 'false',
        })
        environment.start(); self.addCleanup(environment.stop)
        os.environ.pop('CI_CHANNEL', None)
        os.environ.pop('GITHUB_TOKEN', None)  # FIX-GTS-295: requests stay plain URLs here


class RendererRevisionTests(IsolatedWorkflowFiles):
    def test_pinned_revision_uses_source_policy_only(self):
        with patch.object(registry.urllib.request, 'urlopen', return_value=response(policy(RENDERER))) as request:
            self.assertEqual(registry.renderer_revision(SOURCE), RENDERER)
        request.assert_called_once_with('https://raw.githubusercontent.com/RyGT-Team/RyGT/' + SOURCE + '/renderer/source.json', timeout=60)

    def test_head_resolves_official_branch_once(self):
        with patch.object(registry.urllib.request, 'urlopen', side_effect=[response(policy()), response({'sha': RENDERER})]) as request:
            self.assertEqual(registry.renderer_revision(SOURCE), RENDERER)
        self.assertEqual(request.call_count, 2)
        self.assertEqual(request.call_args_list[1].args[0], 'https://api.github.com/repos/RyGT-Team/shadGT/commits/ryty-gpu')

    def test_repository_comparison_ignores_case(self):
        with patch.object(registry.urllib.request, 'urlopen', return_value=response(policy(RENDERER, REPOSITORY.upper()))):
            self.assertEqual(registry.renderer_revision(SOURCE), RENDERER)

    def test_invalid_policy_rejected_without_branch_request(self):
        for config in (policy(repository='https://example.com/foreign.git'), policy(branch='main'), policy(commit='abc'), {}, []):
            with self.subTest(config=config), patch.object(registry.urllib.request, 'urlopen', return_value=response(config)) as request:
                with self.assertRaises((ValueError, RuntimeError, TypeError)):
                    registry.renderer_revision(SOURCE)
                self.assertEqual(request.call_count, 1)

    def test_in_repository_renderer_is_the_source_commit(self):
        # FEAT-RT-058: the renderer is this repository's renderer/ folder, built at the source commit.
        in_repo = {'repository': 'https://github.com/RyGT-Team/RyGT.git', 'path': 'renderer'}
        with patch.object(registry.urllib.request, 'urlopen', return_value=response(in_repo)) as request:
            self.assertEqual(registry.renderer_revision(SOURCE), SOURCE)
        self.assertEqual(request.call_count, 1)
        with patch.dict(os.environ, {'RENDERER_OVERRIDE_SHA': SOURCE}), patch.object(registry.urllib.request, 'urlopen', return_value=response(in_repo)):
            self.assertEqual(registry.renderer_revision(SOURCE), SOURCE)
        with patch.dict(os.environ, {'RENDERER_OVERRIDE_SHA': RENDERER}), patch.object(registry.urllib.request, 'urlopen', return_value=response(in_repo)):
            with self.assertRaises(registry.RendererMoved):
                registry.renderer_revision(SOURCE)
        for config in ({'repository': 'https://example.com/foreign.git', 'path': 'renderer'},
                       {'repository': 'https://github.com/RyGT-Team/RyGT.git', 'path': 'src'}):
            with self.subTest(config=config), patch.object(registry.urllib.request, 'urlopen', return_value=response(config)):
                with self.assertRaises(ValueError):
                    registry.renderer_revision(SOURCE)
        self.assertEqual(registry.renderer_url(SOURCE, SOURCE), f'https://github.com/RyGT-Team/RyGT/tree/{SOURCE}/renderer')
        self.assertEqual(registry.renderer_url(SOURCE, RENDERER), f'https://github.com/RyGT-Team/shadGT/commit/{RENDERER}')

    def test_invalid_head_rejected(self):
        with patch.object(registry.urllib.request, 'urlopen', side_effect=[response(policy()), response({'sha': 'bad'})]):
            with self.assertRaises((ValueError, RuntimeError)):
                registry.renderer_revision(SOURCE)

    def test_version_includes_both_validated_revisions(self):
        self.assertEqual(registry.version(SOURCE, RENDERER), f'development-{SOURCE}-renderer-{RENDERER}')
        self.assertNotEqual(registry.version(SOURCE, RENDERER), registry.version(SOURCE, OTHER))
        for source, renderer in (('bad', RENDERER), (SOURCE, 'bad')):
            with self.subTest(source=source, renderer=renderer), self.assertRaises(ValueError):
                registry.version(source, renderer)


class ResolveTests(IsolatedWorkflowFiles):
    def test_github_only_runtime_and_renderer_overrides_need_no_gitlab_source(self):
        requests = []
        def open_url(url, timeout):
            requests.append(url)
            if url == registry.SOURCE_API + '/commits/' + SOURCE:
                return response({'sha': SOURCE})
            if url == 'https://raw.githubusercontent.com/RyGT-Team/RyGT/' + SOURCE + '/renderer/source.json':
                return response(policy())
            if url == registry.RENDERER_API + '/commits/' + RENDERER:
                return response({'sha': RENDERER})
            self.fail('Unexpected source request: ' + url)
        with patch.dict(os.environ, {'SOURCE_OVERRIDE_SHA': SOURCE, 'RENDERER_OVERRIDE_SHA': RENDERER}), \
                patch.object(registry.urllib.request, 'urlopen', side_effect=open_url):
            registry.resolve('ci')
        self.assertEqual(len(requests), 3)
        self.assertIn('renderer_commit=' + RENDERER, self.workflow_output.read_text())

    def test_missing_github_source_never_falls_back_to_gitlab(self):
        missing = urllib.error.HTTPError('url', 404, 'Not Found', {}, None)
        with patch.dict(os.environ, {'SOURCE_OVERRIDE_SHA': SOURCE}), \
                patch.object(registry.urllib.request, 'urlopen', side_effect=missing) as request, \
                patch('github_source.time.sleep'), \
                patch('github_source.wait_for_commit', side_effect=AssertionError('unexpected fallback')):
            with self.assertRaisesRegex(RuntimeError, 'GitHub did not provide'):
                registry.resolve('ci')
        self.assertTrue(all(call.args[0] == registry.SOURCE_API + '/commits/' + SOURCE
                            for call in request.call_args_list))

    def test_resolve_always_builds_without_registry_requests(self):
        with patch.object(registry.urllib.request, 'urlopen', return_value=response({'sha': SOURCE})) as request, patch.object(registry, 'renderer_revision', return_value=RENDERER):
            registry.resolve('ci')
        request.assert_called_once_with(registry.SOURCE_API + '/commits/development', timeout=60)
        self.assertIn('needed=true', self.workflow_output.read_text())
        self.assertIn('/commit/' + SOURCE, self.summary.read_text())

    def test_shadgt_run_after_the_move_builds_nothing(self):
        # FEAT-RT-058: shadGT's ci-package.yml still calls this workflow with its own commit as the renderer.
        in_repo = {'repository': 'https://github.com/RyGT-Team/RyGT.git', 'path': 'renderer'}
        def open_url(url, timeout):
            if url == registry.SOURCE_API + '/commits/development':
                return response({'sha': SOURCE})
            if url == 'https://raw.githubusercontent.com/RyGT-Team/RyGT/' + SOURCE + '/renderer/source.json':
                return response(in_repo)
            self.fail('Unexpected request: ' + url)
        with patch.dict(os.environ, {'RENDERER_OVERRIDE_SHA': RENDERER}), \
                patch.object(registry.urllib.request, 'urlopen', side_effect=open_url):
            registry.resolve('ci')
        output = self.workflow_output.read_text()
        self.assertIn('needed=false', output)
        self.assertIn('renderer_commit=' + SOURCE, output)
        self.assertIn('Renderer moved into RyGT', self.summary.read_text())
        self.assertIn(RENDERER, self.summary.read_text())

    def test_unknown_channel_rejected_before_network(self):
        with patch.dict(os.environ, {'GITHUB_OUTPUT': 'unused', 'CI_CHANNEL': 'wrong'}), patch.object(registry.urllib.request, 'urlopen') as request:
            with self.assertRaises(ValueError):
                registry.resolve()
            request.assert_not_called()


class VerifyTests(IsolatedWorkflowFiles):
    def test_package_identity_and_checksum_are_validated_without_network(self):
        import hashlib
        import zipfile
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            folder = root / 'source' / 'dist'
            folder.mkdir(parents=True)
            archive = folder / f'RyGT-ci-{SOURCE[:8]}.zip'
            with zipfile.ZipFile(archive, 'w') as package:
                package.writestr(f'{archive.stem}/BUILD_INFO.txt', json.dumps({'renderer_source': f'{REPOSITORY}\n{RENDERER}\n'}))
            digest = hashlib.sha256(archive.read_bytes()).hexdigest()
            archive.with_suffix('.zip.sha256').write_text(f'{digest}  {archive.name}\n')
            manifest = {'schema': 2, 'commit': SOURCE, 'renderer_commit': RENDERER,
                        'variants': [{'channel': 'ci', 'archive': archive.name, 'sha256': digest}]}
            (folder / 'CI-PACKAGES.json').write_text(json.dumps(manifest))
            original = Path.cwd()
            try:
                os.chdir(root)
                with patch.dict(os.environ, {'SOURCE_SHA': SOURCE, 'RENDERER_SHA': RENDERER}), patch.object(registry.urllib.request, 'urlopen') as request:
                    registry.verify('ci')
                    manifest['renderer_commit'] = OTHER
                    (folder / 'CI-PACKAGES.json').write_text(json.dumps(manifest))
                    with self.assertRaises(RuntimeError):
                        registry.verify('ci')
                    manifest['renderer_commit'] = RENDERER
                    (folder / 'CI-PACKAGES.json').write_text(json.dumps(manifest))
                    archive.with_suffix('.zip.sha256').write_text(f'{"0" * 64}  {archive.name}\n')
                    with self.assertRaisesRegex(RuntimeError, 'checksum mismatch'):
                        registry.verify('ci')
                    request.assert_not_called()
            finally:
                os.chdir(original)

    def test_in_repository_renderer_package_is_verified(self):
        # FIX-RT-061: since FEAT-RT-058 the package's renderer is RyGT's renderer/ at the source commit.
        import hashlib
        import zipfile
        for repository, renderer, accepted in (
                ('https://github.com/RyGT-Team/RyGT.git', SOURCE, True),
                ('https://github.com/RyGT-Team/shadGT.git', SOURCE, False),
                ('https://github.com/RyGT-Team/RyGT.git', RENDERER, False)):
            with self.subTest(repository=repository, renderer=renderer), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                folder = root / 'source' / 'dist'
                folder.mkdir(parents=True)
                archive = folder / f'RyGT-ci-{SOURCE[:8]}.zip'
                with zipfile.ZipFile(archive, 'w') as package:
                    package.writestr(f'{archive.stem}/BUILD_INFO.txt', json.dumps({'renderer_source': f'{repository}\n{SOURCE}\n'}))
                digest = hashlib.sha256(archive.read_bytes()).hexdigest()
                archive.with_suffix('.zip.sha256').write_text(f'{digest}  {archive.name}\n')
                (folder / 'CI-PACKAGES.json').write_text(json.dumps({
                    'schema': 2, 'commit': SOURCE, 'renderer_commit': renderer,
                    'variants': [{'channel': 'ci', 'archive': archive.name, 'sha256': digest}]}))
                original = Path.cwd()
                try:
                    os.chdir(root)
                    with patch.dict(os.environ, {'SOURCE_SHA': SOURCE, 'RENDERER_SHA': renderer}):
                        if accepted:
                            registry.verify('ci')
                        else:
                            with self.assertRaises(RuntimeError):
                                registry.verify('ci')
                finally:
                    os.chdir(original)


class WorkflowEnvironmentIsolationTests(unittest.TestCase):
    def test_fixtures_do_not_write_hosted_workflow_files(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            summary, output = root / 'host-summary', root / 'host-output'
            summary.write_text('real hosted summary\n')
            output.write_text('real_output=unchanged\n')
            environment = dict(os.environ, GITHUB_ACTIONS='true',
                               GITHUB_STEP_SUMMARY=str(summary), GITHUB_OUTPUT=str(output))
            completed = subprocess.run([sys.executable, str(Path(__file__).resolve()),
                                        'RendererRevisionTests', 'ResolveTests', 'VerifyTests'],
                                       env=environment, capture_output=True, text=True)
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            self.assertEqual(summary.read_text(), 'real hosted summary\n')
            self.assertEqual(output.read_text(), 'real_output=unchanged\n')


if __name__ == '__main__':
    unittest.main()
