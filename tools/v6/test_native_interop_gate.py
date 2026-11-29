import tempfile
import unittest
from pathlib import Path

from run_native_interop_gate import EXPECTED_MESH, check_build, check_result


class NativeInteropGateTests(unittest.TestCase):
    def test_stale_or_wrong_configuration_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            cache = root / 'CMakeCache.txt'
            text = '\n'.join((f'CMAKE_HOME_DIRECTORY:INTERNAL={root.as_posix()}',
                              'CMAKE_BUILD_TYPE:STRING=Debug', 'UCN_PROFILE:STRING=FULL',
                              'UCN_FEATURE_NATIVE:BOOL=ON', 'UCN_FEATURE_PERSISTENCE:BOOL=ON',
                              'UCN_FEATURE_NATIVE_DYNAMIC:BOOL=ON', 'UCN_BUILD_TESTS:BOOL=ON'))
            for old, new in (('NATIVE_DYNAMIC:BOOL=ON', 'NATIVE_DYNAMIC:BOOL=OFF'),
                             ('BUILD_TYPE:STRING=Debug', 'BUILD_TYPE:STRING=Release'),
                             (root.as_posix(), (root / 'alien').as_posix())):
                cache.write_text(text.replace(old, new), encoding='utf-8')
                with self.assertRaises(ValueError):
                    check_build(root, root, 'FULL', 'Debug')
            cache.write_text(text, encoding='utf-8')
            check_build(root, root, 'FULL', 'Debug')

    def test_success_exit_is_not_enough(self):
        for stdout in ('test result: ok. 0 passed; 0 failed; 0 ignored;',
                       'test result: ok. 14 passed; 0 failed; 0 ignored;',
                       'test result: ok. 16 passed; 0 failed; 0 ignored;',
                       'test result: ok. 18 passed; 0 failed; 1 ignored;',
                       'test result: ok. 18 passed; 1 failed; 0 ignored;'):
            with self.assertRaises(ValueError):
                check_result(stdout)
        self.assertEqual(check_result('test result: ok. 18 passed; 0 failed; 0 ignored;'), 18)
        self.assertEqual(check_result(f'test result: ok. {EXPECTED_MESH} passed; 0 failed; 0 ignored;',
                                      EXPECTED_MESH), EXPECTED_MESH)
        with self.assertRaises(ValueError):
            check_result(f'test result: ok. {EXPECTED_MESH - 1} passed; 0 failed; 1 ignored;',
                         EXPECTED_MESH)


if __name__ == '__main__':
    unittest.main()
