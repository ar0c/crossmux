from pathlib import Path
import runpy
import unittest
import tempfile
import hashlib


class ForkIdentityTest(unittest.TestCase):
    def test_version_and_filename_identify_owner_device_and_revision(self):
        module = runpy.run_path(str(Path(__file__).resolve().parents[1] / "git_branch.py"))
        version, filename = module["x4pro_identity"]("1.5.8", "408dfcd", "260915-181930")
        self.assertEqual(version, "260915-181930-ar0c-1.5.8-x4pro")
        self.assertEqual(filename, "crossmux-ar0c-260915-181930-408dfcd-x4pro-1.5.8.bin")
        self.assertLess(len(version.encode()), 32)

    def test_retired_x4pro_has_no_export_action(self):
        root = Path(__file__).resolve().parents[2]
        module = runpy.run_path(str(root / 'scripts/git_branch.py'))
        class Env(dict):
            def Append(self, **values):
                self.update(values)
            def AddPostAction(self, target, action):
                self.action = action
        env = Env(PIOENV='x4pro', PROJECT_DIR=str(root))
        module['inject_version'](env)
        self.assertNotIn('CPPDEFINES', env)
        self.assertFalse(hasattr(env, 'action'))

    def test_other_development_targets_export_branded_images(self):
        root = Path(__file__).resolve().parents[2]
        module = runpy.run_path(str(root / 'scripts/git_branch.py'))

        class Env(dict):
            def Append(self, **values):
                self.update(values)

            def AddPostAction(self, target, action):
                self.action = action

            def AddBuildMiddleware(self, callback):
                self.middleware = callback

            def Clone(self):
                return Env(self)

            def Object(self, node):
                return self, node

        for pioenv, slug in [('waveshare_epaper_397', 'ws397'), ('papermono', 'pmono')]:
            with self.subTest(pioenv=pioenv):
                env = Env(PIOENV=pioenv, PROJECT_DIR=str(root))
                module['inject_version'](env)
                base_version = module['get_base_version'](str(root))
                short_sha = module['get_git_short_sha'](str(root))
                class VersionNode:
                    def srcnode(self):
                        return self

                    def get_contents(self):
                        return b'CROSSPOINT_VERSION'

                version_env, _ = env.middleware(env, VersionNode())
                self.assertNotIn('CPPDEFINES', env)
                self.assertIn(f'{base_version}-{short_sha[:7]}-{slug}-dev', version_env['CPPDEFINES'][0][1])
                with tempfile.TemporaryDirectory() as directory:
                    image = Path(directory) / 'firmware.bin'
                    image.write_bytes(b'test image bytes')

                    class Node:
                        def get_abspath(self):
                            return str(image)

                    env.action([Node()], [], env)
                    filename = module['dev_artifact_name'](base_version, pioenv, short_sha, image)
                    device = pioenv.replace('_', '-')
                    self.assertTrue(filename.startswith(f'crossmux-ar0c-{base_version}-{device}-'))
                    self.assertEqual((image.parent / filename).read_bytes(), image.read_bytes())

    def test_unsafe_or_untraceable_versions_are_rejected(self):
        module = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'git_branch.py'))
        for base, sha in [('1.5.8', 'unknown'), ('../1.5.8', '408dfcd'), ('1.5.8', 'xyz1234')]:
            with self.subTest(base=base, sha=sha), self.assertRaises(ValueError):
                module['x4pro_identity'](base, sha, '260915-181930')
        for stamp in ('../260915', '260231-120000', '260915-250000', '260915-1200'):
            with self.subTest(stamp=stamp), self.assertRaises(ValueError):
                module['x4pro_identity']('1.5.8', '408dfcd', stamp)


    def test_about_and_splash_screens_use_fork_firmware_name(self):
        root = Path(__file__).resolve().parents[2]
        about = (root / 'src/activities/settings/AboutActivity.cpp').read_text(encoding='utf-8')
        self.assertEqual(about.count('add(tr(STR_ABOUT_FIRMWARE_NAME), tr(STR_FORK_FIRMWARE_NAME));'), 2)
        self.assertNotIn('add(tr(STR_ABOUT_FIRMWARE_NAME), tr(STR_CROSSPOINT));', about)

        settings = (root / 'src/activities/settings/SettingsActivity.cpp').read_text(encoding='utf-8')
        self.assertIn('return tr(STR_FORK_FIRMWARE_NAME);', settings)

        boot = (root / 'src/activities/boot_sleep/BootActivity.cpp').read_text(encoding='utf-8')
        self.assertIn('GUI.drawSplash(renderer, tr(STR_BOOTING), CROSSPOINT_VERSION);', boot)

        base_theme = (root / 'src/components/themes/BaseTheme.cpp').read_text(encoding='utf-8')
        splash_start = base_theme.index('void BaseTheme::drawSplash(')
        splash_end = base_theme.index('\n}', splash_start)
        splash = base_theme[splash_start:splash_end]
        self.assertEqual(splash.count('tr(STR_FORK_FIRMWARE_NAME)'), 2)
        self.assertNotIn('tr(STR_CROSSPOINT)', splash)


if __name__ == "__main__":
    unittest.main()
