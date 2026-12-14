"""Real compiler equivalence and lifecycle through the broker's worker cache."""
import concurrent.futures
import fcntl
import json
import os
from pathlib import Path
import re
import select
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
import unittest

from test_broker import BrokerTestCase
from test_adaptive import stats_response


class ExplicitClangLauncherTest(BrokerTestCase):
    worker_address = '127.0.0.2'

    def test_private_helper_with_masquerade_first_on_path(self):
        compiler = shutil.which('clang++')
        if compiler is None:
            self.skipTest('Clang++ unavailable')
        client = self.build/'distcc'
        wrappers = self.work/'wrappers'
        wrappers.mkdir()
        for name in ('clang', 'clang++', 'distcc-clang'):
            (wrappers/name).symlink_to(client)
        search = str(wrappers) + os.pathsep + self.base_env['PATH']
        self.restart_server(self.build/'distccd', PATH=search)
        self.start_broker(self.host(0, f',tcp,stats={self.stats_ports[0]}'))
        env = dict(self.env, PATH=search, DISTCC_CLANG_LOCAL='1', DISTCC_FRONTEND_REMOTE='1',
                   DISTCC_FALLBACK='0', DISTCC_SKIP_LOCAL_RETRY='1', DISTCC_VERBOSE='1')
        probe = subprocess.run([client, compiler, '-dumpversion'], env=env, capture_output=True,
                               check=True, timeout=30)
        self.assertIn(b'started local compiler libraries', probe.stderr)
        cases = [('cpp', [], b'operation=P'),
                 ('hip', ['--cuda-host-only', '-nogpuinc', '-nogpulib', '-x', 'hip',
                          '--offload-arch=gfx1032', '--offload-arch=gfx90c'], b'prepared AMDGPU offload')]
        for suffix, flags, preparation in cases:
            with self.subTest(language=suffix):
                source = self.work/f'input.{suffix}'
                source.write_text('int main() { return 0; }\n')
                obj = self.work/f'{suffix}.o'
                compiled = subprocess.run([client, compiler, *flags, '-c', source, '-o', obj],
                                          env=env, capture_output=True, check=True, timeout=30)
                self.assertIn(preparation, compiled.stderr)
                self.assertIn(b'pooled TCP job completed', compiled.stderr)
                program = self.work/suffix
                subprocess.run([client, compiler, '-fuse-ld=lld', obj, '-o', program], env=env,
                               check=True, capture_output=True, timeout=30)
                subprocess.run([program], check=True, timeout=5)


class LocalClangTest(BrokerTestCase):
    def start_local(self, hosts=None):
        compiler = shutil.which('clang')
        if not compiler:
            self.skipTest('Clang unavailable')
        self.compiler = compiler
        self.broker = self.start_broker(hosts=hosts)
        self.env.update(DISTCC_HOSTS='localhost/4', DISTCC_VERBOSE='1',
                        DISTCC_LOG=str(self.work/'client.log'),
                        PATH=str(self.build)+os.pathsep+self.env['PATH'])

    def command(self, arguments, reused=True, **options):
        return subprocess.run(([str(self.build/'distcc')] if reused else [])+
                              [self.compiler, *arguments], env=self.env, cwd=self.work,
                              capture_output=True, timeout=30, **options)

    def test_resident_worker_releases_inherited_caller_pipe(self):
        self.start_local()
        reader, writer = os.pipe()
        try:
            result = self.command(['-dumpversion'], pass_fds=(writer,))
            self.assertEqual(result.returncode, 0, result.stderr)
        finally:
            os.close(writer)
        try:
            self.assertTrue(select.select([reader], [], [], 2)[0],
                            'A completed command must not keep its caller waiting for EOF')
            self.assertEqual(os.read(reader, 1), b'')
            again = self.command(['-dumpversion'])
            self.assertEqual((again.returncode, again.stdout), (0, result.stdout))
            self.assertEqual((self.work/'client.log').read_text().count(
                'started local compiler libraries'), 1)
        finally:
            os.close(reader)

    def test_local_reuse_opt_out(self):
        self.start_local()
        self.env['DISTCC_CLANG_LOCAL'] = '0'
        result = self.command(['-dumpversion'], check=True)
        self.assertEqual(result.stdout, self.command(['-dumpversion'], reused=False, check=True).stdout)
        self.assertNotIn('local compiler libraries', (self.work/'client.log').read_text())

    def test_compiler_helper_discovers_broker_in_request_environment(self):
        capacity = self.peer(stats_response(cpus=4, jobs=4, cores=4))
        self.start_local(self.host(0, f',tcp,stats={capacity.port}'))
        self.source.write_text('\n'.join(f'unsigned f{i}(unsigned n) {{for (int j=0;j<100;j++) '
                                         f'n=n*33+j+{i}; return n;}}' for i in range(8)))
        result = self.discovered_command('sh', '-c', '"$@" && exec "$@"', 'sh',
                                         self.build/'distcc', self.compiler, '-O2', '-c', self.source,
                                         '-o', self.work/'out.o')
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn(b'distcc codegen: 2 parts', result.stdout)
        self.assertIn('reused local compiler libraries', (self.work/'client.log').read_text())

    @unittest.skipUnless(shutil.which('strace'), 'strace required')
    def test_prepared_local_cc1_reuses_frontend(self):
        log = self.work/'client.log'
        def capacity():
            busy = int(not log.exists() or 'operation=P' not in log.read_text())
            return stats_response(cpus=1, cores=1, jobs=1, capacity=1, busy=busy,
                                  running=busy, queued=0, preparing=0, returning=0)
        peer = self.peer(capacity)
        self.base_env = dict(self.base_env, DISTCC_VERBOSE='1')
        self.start_local(self.host(0, f',tcp,stats={peer.port}', slots=1))
        self.env.update(DISTCC_FRONTEND_REMOTE='1', DISTCC_FRONTEND_ROOTS=str(self.work))
        resident = self.trace_local_worker()
        self.command(['-dumpversion'], check=True)  # Warm the compiler before tracing the client.
        (self.work/'value.h').write_text('#define VALUE 42\n')
        self.source.write_text('#include "value.h"\nint main(void) { return VALUE != 42; }\n')
        trace = self.work/'client.exec'
        def traced(*args):
            return subprocess.run(['strace', '-f', '-qq', '-e', 'execve', '-o', trace,
                                   self.build/'distcc', self.compiler, *args], cwd=self.work,
                                  env=self.env, capture_output=True, timeout=20)
        before = log.stat().st_size
        result = traced('-O2', '-fprofile-instr-generate', '-MD', '-MF', 'object.d',
                        '-c', self.source, '-o', 'object.o')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('prepared=1', (self.work/'broker.log').read_text())
        for op in 'IPC':
            self.assertIn('operation='+op, log.read_text()[before:])
        self.assertIn(b'distcc codegen plan:', result.stderr)
        self.assertNotIn('"-cc1"', trace.read_text())
        self.assertNotRegex(resident.read_text(), r'execve\([^\n]*"-cc1"')
        self.assertIn('value.h', (self.work/'object.d').read_text())
        self.command(['-fprofile-instr-generate', 'object.o', '-o', 'check'], reused=False, check=True)
        subprocess.run([self.work/'check'], check=True, cwd=self.work)

        (self.work/'empty.s').touch()
        before = log.stat().st_size
        result = traced('-cc1as', '-triple', subprocess.check_output(
            [self.compiler, '-dumpmachine'], text=True).strip(), '-filetype', 'obj',
            '-o', 'asm.o', 'empty.s')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn('operation=C', log.read_text()[before:])
        self.assertIn(f'execve("{self.compiler}",', trace.read_text())

    def test_request_environment_is_independent_of_worker_image(self):
        hosts = self.host(0, ',tcp')
        self.start_local(hosts)
        self.env.pop('LD_BIND_NOW', None)
        self.env.update(DISTCC_FRONTEND_REMOTE='1', DISTCC_HOSTS=hosts,
                        DISTCC_FRONTEND_ROOTS=str(self.work))
        # Observe libc lookups inside the real helper. Snapshot each request
        # once, including variables the current driver might never consult.
        library = self.work/'inspect.so'
        subprocess.run([self.compiler, '-shared', '-fPIC', '-x', 'c', '-', '-o', library],
                       input=b'''
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
char *getenv(const char *key) {
    const char *path = secure_getenv("CUSTOM_REQUEST");
    int fd = path ? open(path, O_CREAT|O_EXCL|O_WRONLY, 0600) : -1;
    if (fd >= 0) {
        dprintf(fd, "%s\\n%s\\n%s\\n%s\\n", secure_getenv("CPATH"),
                secure_getenv("SOURCE_DATE_EPOCH"), secure_getenv("TMPDIR"), secure_getenv("PWD"));
        close(fd);
    }
    return secure_getenv(key);
}
''', check=True)
        helper = self.work/'inspect-clang'
        helper.write_text('#!/bin/sh\nexport LD_PRELOAD=' + shlex.quote(str(library)) +
                          '\nexec ' + shlex.quote(str(self.build/'distcc-clang')) + ' "$@"\n')
        helper.chmod(0o755)
        self.env['DISTCC_CLANG_DRIVER'] = helper.name
        self.env['PATH'] = str(self.work) + os.pathsep + self.env['PATH']
        self.source.write_text('#include <value.h>\nconst char stamp[] = __DATE__;\n'
                               'int main(void) { return VALUE; }\n')
        for i in (1, 2):
            directory = self.work/f'env-{i}'
            directory.mkdir()
            (directory/'value.h').write_text(f'#define VALUE {i}\n')
            (directory/'cwd').symlink_to(self.work)
            self.env.update(PWD=str(directory/'cwd'), SHLVL=str(i), CFLAGS=f'-O{i}',
                            CPATH=str(directory), SOURCE_DATE_EPOCH=str(86400*i),
                            TMPDIR=str(directory), LIBRARY_PATH=str(directory))
            # C runs the native preprocessor. P plans a remote frontend with
            # the driver's current header search; L prints its current -L path.
            args = ['-E', '-P', str(self.source)]
            self.env['CUSTOM_REQUEST'] = str(directory/'C')
            self.assertEqual(self.command(args, check=True).stdout,
                             self.command(args, False, check=True).stdout)
            self.env['CUSTOM_REQUEST'] = str(directory/'P')
            self.command(['-c', str(self.source), '-o', str(self.work/'env.o')], check=True)
            self.env['CUSTOM_REQUEST'] = str(directory/'L')
            link = self.command(['env.o', '-v', '-fuse-ld=lld', '-o', 'env'])
            self.assertEqual(link.returncode, 0, link.stderr)
            self.assertIn(('-L'+str(directory)).encode(), link.stderr)
            self.assertEqual(subprocess.run([self.work/'env']).returncode, i)
            for operation in 'CPL':
                self.assertEqual((directory/operation).read_text().splitlines(),
                                 [self.env[k] for k in ('CPATH', 'SOURCE_DATE_EPOCH', 'TMPDIR', 'PWD')])
        log = self.work/'client.log'
        self.assertEqual(log.read_text().count('started local compiler libraries'), 1)
        for op in 'CPL': self.assertIn('operation='+op, log.read_text())
        self.env['LD_BIND_NOW'] = '1'
        self.command(['-dumpversion'], check=True)
        self.assertEqual(log.read_text().count('started local compiler libraries'), 2)

    def test_worker_startup_uses_transport_deadline_and_reaps_timeout(self):
        self.start_local()
        helpers = self.work/'slow-start'
        helpers.mkdir()
        helper = helpers/'distcc-clang'
        pidfile = self.work/'startup.pid'
        helper.write_text('#!/bin/sh\necho $$ > ' + shlex.quote(str(pidfile)) +
                          '\nsleep 6\nexec ' + shlex.quote(str(self.build/'distcc-clang')) +
                          ' "$@"\n')
        helper.chmod(0o755)
        self.env['DISTCC_CLANG_DRIVER'] = str(helper)
        original = self.command(['-dumpversion'], reused=False)
        result = self.command(['-dumpversion'])
        self.assertEqual((result.returncode, result.stdout, result.stderr),
                         (original.returncode, original.stdout, original.stderr))
        self.assertIn('started local compiler libraries', (self.work/'client.log').read_text())

        # Force a cold start with a different helper. The timeout itself
        # belongs to the requesting client.
        second = helpers/'second-clang'
        second.symlink_to(helper)
        self.env['DISTCC_CLANG_DRIVER'] = str(second)
        self.env['DISTCC_IO_TIMEOUT'] = '1'
        result = self.command(['-dumpversion'])
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(Path('/proc', pidfile.read_text().strip()).exists())
        self.assertIn('IO timeout', (self.work/'client.log').read_text())


    def test_wrapper_name_containing_distcc_is_a_compiler(self):
        self.start_local()
        wrappers = self.work/'wrappers'
        drivers = self.work/'distcc-toolchain'
        wrappers.mkdir()
        drivers.mkdir()
        name = 'distcc-test-driver'
        (wrappers/name).symlink_to(self.build/'distcc')
        driver = drivers/name
        driver.write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n')
        driver.chmod(0o755)
        env = dict(self.env, PATH=os.pathsep.join((str(wrappers), str(drivers), self.env['PATH'])))
        result = subprocess.run([wrappers/name, '--version'], env=env, check=True,
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.stdout, '--version\n')

        # Compiler discovery must skip the masquerade but accept a real
        # compiler in a directory whose name happens to contain "distcc".
        name = 'clang-99997'
        (wrappers/name).symlink_to(self.build/'distcc')
        (drivers/name).symlink_to(self.compiler)
        result = subprocess.run([self.build/'distcc', name, '-dumpversion'], env=env,
                                capture_output=True, check=True, timeout=10)
        self.assertEqual(result.stdout, subprocess.check_output([self.compiler, '-dumpversion']))
        self.assertIn('started local compiler libraries', (self.work/'client.log').read_text())

    def use_unpackaged_clang(self):
        driver = self.work/'clang-99999'
        driver.write_text('#!/bin/sh\nif [ "$1" = -dumpversion ]; then echo 99999; exit 0; fi\n'
                          'exec ' + shlex.quote(self.compiler) + ' "$@"\n')
        driver.chmod(0o755)
        self.compiler = str(driver)

    def test_clang_tools_run_with_their_original_arguments(self):
        self.start_local()
        self.env.update(DISTCC_FALLBACK='0', DISTCC_FRONTEND_REMOTE='1')
        for name in ('hipify-clang', 'distcc-clang', 'clang-linker-wrapper', 'clang-offload-bundler',
                     'clang-scan-deps', 'clang-tidy', 'clang-format', 'clang-cl', 'clang-23.'):
            with self.subTest(tool=name):
                tool = self.work/name
                tool.write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n')
                tool.chmod(0o755)
                self.compiler = str(tool)
                args = ['input.a', '-o', 'out']
                result = self.command(args, text=True)
                self.assertEqual((result.returncode, result.stdout.splitlines()), (0, args))
        self.assertNotIn('--native-worker', (self.work/'client.log').read_text())

    def test_missing_driver_uses_native_exec_diagnostic(self):
        self.saturate_frontend()
        # clang is present in PATH. An explicit bad path must still fail.
        for driver in ('clang-99998', self.work/'absent/clang', self.source/'clang'):
            for args in (['-dumpversion'], ['-c', str(self.source), '-o', 'absent.o']):
                with self.subTest(driver=driver, args=args):
                    self.compiler = str(driver)
                    result = self.command(args)
                    self.assertEqual(result.returncode, 110, result.stderr)
        log = (self.work/'client.log').read_text()
        self.assertIn('failed to exec', log)
        self.assertNotIn('--native-worker', log)

    def test_versioned_clang_cpp_preserves_preprocessor_mode(self):
        self.start_local()
        alias = self.work/'x86_64-pc-linux-gnu-clang-cpp-23.1'
        alias.symlink_to(self.compiler)
        self.compiler = str(alias)
        args = ['-P', str(self.source)]
        expected = self.command(args, False, check=True)
        result = self.command(args, check=True)
        self.assertIn(b'int main', result.stdout)
        self.assertEqual(result.stdout, expected.stdout)
        self.assertIn('operation=C', (self.work/'client.log').read_text())

    def test_unreachable_broker_runs_local_driver_but_fails_planning(self):
        self.start_local()
        self.env.update(DISTCC_BROKER=str(self.work/'missing.sock'), DISTCC_RECONNECT_TIMEOUT='0',
                        DISTCC_FALLBACK='0', DISTCC_FRONTEND_REMOTE='1')
        result = self.command(['-dumpversion'])
        self.assertEqual((result.returncode, result.stdout), (0, self.command(['-dumpversion'], False).stdout))
        self.command(['-c', str(self.source), '-o', 'in.o'], False, check=True)
        result = self.command(['in.o', '-o', 'linked'])
        self.assertEqual(result.returncode, 0, result.stderr)
        result = self.command(['-fprofile-instr-generate', '-c', str(self.source), '-o', 'profile.o'])
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.work/'profile.o').exists())

    def saturate_frontend(self):
        capacity = self.peer(stats_response(cpus=1, cores=1, jobs=1))
        self.start_local(self.host(0, f',tcp,stats={capacity.port}', slots=1))
        self.env.update(DISTCC_FRONTEND_REMOTE='1', DISTCC_FALLBACK='0')
        self.assertEqual(self.receive(self.request(15)), (0, 1, []))
        self.assertEqual(self.receive(self.request(15)), (0, 0, []))

    def test_missing_frontend_is_cached_across_local_and_prepared_requests(self):
        self.base_env = dict(self.base_env, DISTCC_VERBOSE='1')
        self.saturate_frontend()
        self.use_unpackaged_clang()
        helper = self.work/'distcc-clang'
        helper.write_text('#!/bin/sh\necho "$1" >> startups\nexec ' +
                          shlex.quote(str(self.build/'distcc-clang')) + ' "$@"\n')
        helper.chmod(0o755)
        self.env['DISTCC_CLANG_DRIVER'] = str(helper)
        for i, extra in enumerate(([], [], ['-fprofile-instr-generate'])):
            obj = self.work/f'output-{i}.o'
            result = self.command(['-c', str(self.source), '-o', str(obj), *extra])
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertGreater(obj.stat().st_size, 0)
        self.assertEqual((self.work/'startups').read_text().splitlines(), ['--native-worker'])
        self.assertNotIn('input preparation command=12 ', (self.work/'broker.log').read_text())

    def test_broken_frontend_fails_with_fallback_disabled(self):
        self.saturate_frontend()
        helper = self.work/'distcc-clang'
        helper.write_text('#!/bin/sh\nexit 1\n')
        helper.chmod(0o755)
        self.env['DISTCC_CLANG_DRIVER'] = str(helper)
        result = self.command(['-c', str(self.source), '-o', 'broken.o'])
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.work/'broken.o').exists())
        self.assertIn('fallbacks are disabled', (self.work/'client.log').read_text())

    def test_auxiliary_input_planning_without_a_broker_uses_the_compiler_major(self):
        self.start_local()
        del self.env['DISTCC_BROKER']
        for supported in (True, False):
            with self.subTest(supported=supported):
                if not supported:
                    self.use_unpackaged_clang()
                log = self.work/'client.log'
                log.unlink(missing_ok=True)
                obj = self.work/'profile.o'
                result = self.command(['-fprofile-instr-generate', '-c', str(self.source), '-o', str(obj)])
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual('operation=I' in log.read_text(), supported)
                self.assertGreater(obj.stat().st_size, 0)
                obj.unlink()

    def test_missing_native_module_or_dependency_is_not_an_unsupported_major(self):
        self.saturate_frontend()
        version = self.command(['-dumpversion'], reused=False, check=True, text=True).stdout
        launcher = self.work/'distcc-clang'
        shutil.copy2(self.build/'distcc-clang', launcher)
        slot = self.work/('distcc-clang-' + version.split('.')[0])
        slot.write_text('invalid executable')
        slot.chmod(0o755)
        self.env['DISTCC_CLANG_DRIVER'] = str(launcher)
        result = self.command(['-c', str(self.source), '-o', 'broken.o'])
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.work/'broken.o').exists())

    def test_driver_config_without_remote_frontend_is_local(self):
        self.saturate_frontend()
        self.env['DISTCC_FRONTEND_REMOTE'] = '0'
        config = self.work/'settings.cfg'
        config.write_text('-DDRIVER_CONFIG=1\n')
        self.source.write_text('#ifndef DRIVER_CONFIG\n#error config missing\n#endif\nint value;\n')
        for args in (['--config', str(config)], [f'--config={config}']):
            result = self.command([*args, '-c', str(self.source), '-o', 'configured.o'])
            self.assertEqual(result.returncode, 0, result.stderr)
            (self.work/'configured.o').unlink()
        self.assertNotIn('operation=P', (self.work/'client.log').read_text())

    def test_link_without_resident_library_uses_driver(self):
        self.start_local()
        self.env.update(DISTCC_VERBOSE='0', DISTCC_FALLBACK='0')
        self.use_unpackaged_clang()
        (self.work/'source.c').write_text('int main(void) { return 0; }\n')
        original = self.command(['-c', 'source.c', '-o', 'source.o'], reused=False)
        self.assertEqual(original.returncode, 0, original.stderr)
        for extra in ([], ['-Wl,--distcc-invalid-link-option']):
            with self.subTest(extra=extra):
                args = ['-fuse-ld=lld', 'source.o', '-o', 'linked', *extra]
                original = self.command(args, reused=False)
                expected = (self.work/'linked').read_bytes() if not original.returncode else None
                (self.work/'linked').unlink(missing_ok=True)
                result = self.command(args)
                self.assertEqual((result.returncode, result.stdout, result.stderr),
                                 (original.returncode, original.stdout, original.stderr))
                if expected is not None:
                    self.assertEqual((self.work/'linked').read_bytes(), expected)
                    subprocess.run([str(self.work/'linked')], check=True)
                else:
                    self.assertFalse((self.work/'linked').exists())

    def test_bfd_link_plan_preserves_output_and_diagnostics(self):
        self.start_local()
        (self.work/'source.c').write_text('int main(void) { return 0; }\n')
        self.assertEqual(self.command(['-c', 'source.c', '-o', 'source.o'], reused=False).returncode, 0)
        for flags in ([], ['-v'], ['-Wno-unused-command-line-argument']):
            with self.subTest(flags=flags):
                args = ['-fuse-ld=bfd', *flags, 'source.o', '-o', 'linked']
                original = self.command(args, reused=False)
                self.assertEqual(original.returncode, 0, original.stderr)
                output = (self.work/'linked').read_bytes()
                result = self.command(args)
                self.assertEqual((result.returncode, result.stdout, result.stderr),
                                 (original.returncode, original.stdout, original.stderr))
                self.assertEqual((self.work/'linked').read_bytes(), output)
        log = (self.work/'client.log').read_text()
        self.assertIn('operation=L', log)
        self.assertNotRegex(log, r'forking to execute: (?:\S*/)?distcc-link\b')

    def test_link_plan_driver_error_is_not_success_or_local_retry(self):
        self.start_local()
        for args in (['absent.o', '-o', 'linked'],
                     ['absent.o', '-fnot-a-clang-option', '-o', 'linked']):
            with self.subTest(args=args):
                original = self.command(args, reused=False)
                result = self.command(args)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual((result.returncode, result.stderr),
                                 (original.returncode, original.stderr))
                self.assertFalse((self.work/'linked').exists())

    def test_link_plan_response_file_and_explicit_linker_path(self):
        self.start_local()
        linker = shutil.which('ld.bfd')
        if not linker:
            self.skipTest('BFD required')
        (self.work/'source.c').write_text('int main(void) { return 0; }\n')
        self.assertEqual(self.command(['-c', 'source.c', '-o', 'source.o'], reused=False).returncode, 0)
        (self.work/'link.rsp').write_text('-fuse-ld=' + linker + ' source.o -o linked\n')
        original = self.command(['@link.rsp'], reused=False)
        self.assertEqual(original.returncode, 0, original.stderr)
        output = (self.work/'linked').read_bytes()
        result = self.command(['@link.rsp'])
        self.assertEqual((result.returncode, result.stdout, result.stderr),
                         (original.returncode, original.stdout, original.stderr))
        self.assertEqual((self.work/'linked').read_bytes(), output)

    def test_link_plan_config_diagnostics_are_not_duplicated(self):
        self.start_local()
        (self.work/'source.c').write_text('int main(void) { return 0; }\n')
        self.assertEqual(self.command(['-c', 'source.c', '-o', 'source.o'], reused=False).returncode, 0)
        for option in ('-ccc-print-bindings', '-ccc-print-phases'):
            with self.subTest(option=option):
                config = self.work/'driver.cfg'
                config.write_text(option+'\n')
                args = ['--config='+str(config), 'source.o', '-o', 'linked']
                original = self.command(args, reused=False)
                result = self.command(args)
                self.assertEqual((result.returncode, result.stdout, result.stderr),
                                 (original.returncode, original.stdout, original.stderr))
                self.assertFalse((self.work/'linked').exists())

    def test_absolute_masquerade_matches_path_directory_identity(self):
        self.start_local()
        wrappers = self.work / 'wrappers'
        wrappers.mkdir()
        compiler = wrappers / Path(self.compiler).name
        compiler.symlink_to(self.build / 'distcc')
        alias = self.work / 'alias'
        alias.symlink_to(wrappers, target_is_directory=True)
        source = self.work / 'main.c'
        source.write_text('int main(void) { return 0; }\n')
        for directory in (str(wrappers) + '/', str(wrappers) + '/.', str(alias), '.'):
            with self.subTest(directory=directory):
                env = dict(self.env, PATH=directory + os.pathsep +
                           str(Path(self.compiler).parent) + os.pathsep + self.env['PATH'])
                obj, exe = self.work / 'main.o', self.work / 'main'
                for arguments in (['-c', str(source), '-o', str(obj)],
                                  [str(obj), '-o', str(exe)]):
                    result = subprocess.run([str(compiler), *arguments], cwd=wrappers,
                                            env=env, capture_output=True, timeout=20)
                    self.assertEqual(result.returncode, 0, result.stderr)
                subprocess.run([str(exe)], check=True, timeout=5)

    def test_ccache_compiler_query_completes_with_resident_worker(self):
        self.start_local()
        ccache = shutil.which('ccache')
        if not ccache:
            self.skipTest('ccache unavailable')
        wrappers = self.work/'wrappers'
        wrappers.mkdir()
        name = Path(self.compiler).name
        (wrappers/name).symlink_to(self.build/'distcc')
        # Portage disables ccache in src_test; this test exercises it explicitly.
        self.env.pop('CCACHE_DISABLE', None)
        self.env.update(CCACHE_DIR=str(self.work/'ccache'),
                        CCACHE_CONFIGPATH=str(self.work/'ccache.conf'),
                        CCACHE_COMPILERCHECK='%compiler% -dumpversion',
                        PATH=str(wrappers)+os.pathsep+str(Path(self.compiler).parent)+
                             os.pathsep+self.env['PATH'])
        (self.work/'source.c').write_text('int answer(void) { return 42; }\n')
        result = subprocess.run([ccache, name, '-c', 'source.c', '-o', 'source.o'],
                                env=self.env, cwd=self.work, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.work/'source.o').is_file())
        self.assertIn('reused local compiler libraries', (self.work/'client.log').read_text())

    def test_profile_preprocessing_preserves_output_and_ccache_identity(self):
        # The broker needs a local TCP worker to grant direct execution of
        # ccache's compile command, just as on an installed worker/client.
        self.start_local(self.host(0, f',tcp,stats={self.stats_ports[0]}'))
        profdata, ccache = shutil.which('llvm-profdata'), shutil.which('ccache')
        if not profdata or not ccache:
            self.skipTest('llvm-profdata and ccache required')
        (self.work/'training.c').write_text('int main(void) { return 0; }\n')
        training = self.command(['-fprofile-generate', 'training.c', '-o', 'training'], False)
        self.assertEqual(training.returncode, 0, training.stderr)
        subprocess.run([str(self.work/'training')], cwd=self.work, check=True,
                       env=dict(self.env, LLVM_PROFILE_FILE=str(self.work/'training.profraw')))
        subprocess.run([profdata, 'merge', 'training.profraw', '-o', 'training.profdata'],
                       cwd=self.work, check=True, capture_output=True)
        profile = '-fprofile-use='+str(self.work/'training.profdata')
        sources = {'first.c': 'int first(void) { return 1; }\n',
                   'second.c': 'int second(void) { return 2; }\n'}
        for name, content in sources.items():
            (self.work/name).write_text(content)
            for flags in ([profile, '-E'], ['-E', profile]):
                expected = self.command([*flags, '-o', 'result.i', name], False)
                self.assertEqual(expected.returncode, 0, expected.stderr)
                data = (self.work/'result.i').read_bytes()
                (self.work/'result.i').unlink()
                result = self.command([*flags, '-o', 'result.i', name])
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue((self.work/'result.i').is_file(), result.stderr)
                self.assertEqual((self.work/'result.i').read_bytes(), data)
                self.assertEqual((self.work/name).read_text(), content)
        wrappers = self.work/'wrappers'
        wrappers.mkdir()
        compiler = Path(self.compiler).name
        (wrappers/compiler).symlink_to(self.build/'distcc')
        self.env.pop('CCACHE_DISABLE', None)
        self.env.update(CCACHE_DIR=str(self.work/'ccache'),
                        CCACHE_CONFIGPATH=str(self.work/'ccache.conf'),
                        CCACHE_LOGFILE=str(self.work/'ccache.log'),
                        DISTCC_VERBOSE='0',
                        PATH=str(wrappers)+os.pathsep+str(Path(self.compiler).parent)+
                             os.pathsep+self.env['PATH'])
        for repetition in range(2):
            for name in sources:
                args = [profile, '-c', name, '-o', 'result.o', '-MMD', '-MF', 'result.d']
                expected = self.command(args, False)
                self.assertEqual(expected.returncode, 0, expected.stderr)
                artifacts = [(self.work/f).read_bytes() for f in ('result.o', 'result.d')]
                try:
                    result = subprocess.run([ccache, compiler, *args], cwd=self.work,
                                            env=self.env, capture_output=True, timeout=30)
                except subprocess.TimeoutExpired as error:
                    error.add_note((self.work/'client.log').read_text()[-2400:])
                    error.add_note((self.work/'ccache.log').read_text()[-1800:])
                    raise
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual([(self.work/f).read_bytes() for f in ('result.o', 'result.d')],
                                 artifacts)
                self.assertEqual(result.stderr, expected.stderr)
        self.assertEqual((self.work/'ccache.log').read_text().count('Result: direct_cache_hit'), 2)

    def test_driver_alias_preserves_target_and_explicit_overrides(self):
        self.start_local()
        target = subprocess.check_output([self.compiler, '-dumpmachine'], text=True).strip()
        if not target.startswith(('x86_64', 'i686')):
            self.skipTest('x86 compiler required')
        compiler = self.compiler
        (self.work/'source.S').write_text('.text\n.globl probe\nprobe:\nret\n')
        cases = [('i686', [], 1), ('i686', ['--target=x86_64-pc-linux-gnu'], 2),
                 ('i686', ['-m64'], 2), ('x86_64', ['-m32'], 1)]
        for target, flags, elf_class in cases:
            with self.subTest(target=target, flags=flags):
                alias = self.work/(target + '-pc-linux-gnu-clang')
                if not alias.exists():
                    alias.symlink_to(compiler)
                self.compiler = str(alias)
                artifacts = []
                for reused in (False, True):
                    result = self.command(['-march=native', '-mtune=native', *flags,
                                           '-c', 'source.S', '-o', 'out'], reused)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    artifacts.append((self.work/'out').read_bytes())
                    (self.work/'out').unlink()
                self.assertEqual(artifacts[0][:5], b'\x7fELF' + bytes([elf_class]))
                self.assertEqual(artifacts[1], artifacts[0])
        self.assertIn('reused local compiler libraries', (self.work/'client.log').read_text())

    def test_driver_alias_selects_cxx_mode(self):
        self.start_local()
        compiler = shutil.which('clang++')
        if not compiler:
            self.skipTest('Clang C++ driver unavailable')
        self.compiler = compiler
        (self.work/'source.cc').write_text('#include <vector>\n'
            'int main() { std::vector<int> values{42}; return values.at(0) != 42; }\n')
        for reused in (False, True):
            result = self.command(['source.cc', '-o', 'out'], reused)
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([self.work/'out'], check=True, capture_output=True)
            (self.work/'out').unlink()
        self.assertIn('reused local compiler libraries', (self.work/'client.log').read_text())

    def test_verbose_link_preserves_implicit_library_diagnostics(self):
        self.start_local()
        saved = dict(self.env)
        self.start_broker(self.host(0, f',tcp,stats={self.stats_ports[0]}'), name='verbose-link')
        saved.update({key: self.env[key] for key in ('DISTCC_HOSTS', 'DISTCC_BROKER')})
        self.env = saved
        self.env.pop('DISTCC_VERBOSE', None)
        (self.work/'openmp.c').write_text('#include <omp.h>\n'
            'int main(void) { return omp_get_max_threads() < 1; }\n')
        compiled = self.command(['-fopenmp', '-c', 'openmp.c', '-o', 'openmp.o'])
        self.assertEqual(compiled.returncode, 0, compiled.stderr)
        expected_link_line = None
        for reused in (False, True):
            result = self.command(['-v', '-fopenmp', '-fuse-ld=lld', 'openmp.o', '-o', 'out'], reused)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(b'clang version', result.stderr)
            self.assertIn(b'-lomp', result.stderr)
            self.assertIn(b'ld.lld', result.stderr)
            link_line, = [line for line in result.stderr.splitlines()
                          if b'ld.lld' in line and b'openmp.o' in line]
            # Libtool filters for an unquoted -L and then splits this line on
            # whitespace to find implicit objects and runtime libraries.
            self.assertIn(b' -L', link_line)
            self.assertIn(b'-lc', link_line.split())
            if expected_link_line is None: expected_link_line = link_line
            self.assertEqual(link_line, expected_link_line)
            subprocess.run([self.work/'out'], check=True, capture_output=True)
        (self.work/'out').unlink()
        result = self.command(['-###', '-fopenmp', '-fuse-ld=lld', 'openmp.o', '-o', 'out'])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b'-lomp', result.stderr)
        self.assertFalse((self.work/'out').exists())

    def test_large_command_preserves_driver_arguments(self):
        self.start_local()
        source = self.work/'source with spaces.c'
        source.write_text('#ifndef LAST_ARGUMENT\n#error lost argument\n#endif\n'
                          'int main(void) { return LAST_ARGUMENT != 123; }\n')
        result = self.command(['-fno-inline']*4096 + ['-DLAST_ARGUMENT=123',
                              str(source), '-o', str(self.work/'program')])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('reused local compiler libraries', (self.work/'client.log').read_text())
        subprocess.run([str(self.work/'program')], check=True)

    def test_command_file_preserves_filesystem_bytes(self):
        self.start_local()
        source = self.work/os.fsdecode(b'source-\xff.c')
        source.write_text('int main(void) { return 0; }\n')
        result = self.command([str(source), '-o', str(self.work/'program')])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b'reused local compiler libraries', (self.work/'client.log').read_bytes())
        subprocess.run([str(self.work/'program')], check=True)

    def test_real_driver_outputs_and_errors(self):
        self.start_local()
        (self.work/'source.c').write_text('#include <stdio.h>\nint main(void) { puts("local"); return 0; }\n')
        (self.work/'source.cc').write_text('#include <vector>\nint main() { std::vector<int> v{1,2}; return v[1]!=2; }\n')
        (self.work/'warning.c').write_text('#warning diagnostic must be finalized\nint value;\n')
        (self.work/'error.c').write_text('#error diagnostic must be finalized\n')
        (self.work/'options.rsp').write_text('-O2 -c source.c -o out -MMD -MF out.d')
        cases = [
            ['-O2', '-c', 'source.c', '-o', 'out', '-MMD', '-MF', 'out.d'],
            ['-O2', '-flto=thin', '-fuse-ld=lld', 'source.c', '-o', 'out'],
            ['-O2', '-fuse-ld=bfd', 'source.c', '-o', 'out'],
            ['--driver-mode=g++', 'source.cc', '-o', 'out'],
            ['-m32', 'source.c', '-o', 'out'],
            ['-E', '-dM', 'source.c'], ['@options.rsp'], ['--version'],
            ['-cc1','-help'],
            ['-c', 'source.c', '/wd4189', '-o', 'out'],
            ['-c', 'source.c', '-fno-such-distcc-option', '-o', 'out'],
            ['-c', 'source.c', '-Werror=unknown-warning-option',
             '-Wdistcc-unknown-warning', '-o', 'out'],
            ['-c', 'warning.c', '-Werror', '-o', 'out'],
            ['-c', 'warning.c', '-o', 'out', '-serialize-diagnostics', 'out.dia'],
            ['-c', 'error.c', '-o', 'out', '-serialize-diagnostics', 'out.dia'],
        ]
        for arguments in cases:
            with self.subTest(arguments=arguments):
                outputs = []
                for reused in (False, True):
                    for name in ('out', 'out.d', 'out.dia'): (self.work/name).unlink(missing_ok=True)
                    result = self.command(arguments, reused)
                    artifacts = {name:(self.work/name).read_bytes() for name in ('out','out.d','out.dia')
                                 if (self.work/name).exists()}
                    outputs.append((result.returncode,result.stdout,artifacts))
                    if not result.returncode and '-c' not in arguments and arguments[0] != '@options.rsp' and 'out' in artifacts:
                        subprocess.run([str(self.work/'out')],check=True,capture_output=True)
                self.assertEqual(outputs[0],outputs[1],result.stderr.decode())
                if result.returncode:
                    self.assertIn(b'error:',result.stderr)
        log = (self.work/'client.log').read_text()
        # Compile-only commands can use distcc's separate prepared-input path;
        # driver queries, preprocessing and link commands take the local path.
        self.assertGreaterEqual(log.count('reused local compiler libraries'),6)
        self.assertEqual(log.count('started local compiler libraries'),1)

    def test_source_and_link_retains_object_and_archive_inputs(self):
        self.start_local()
        (self.work/'main.c').write_text(
            'extern int version(void), extra(void);\n'
            'int main(void) { return version()+extra()!=42; }\n')
        (self.work/'version.c').write_text('int version(void) { return 40; }\n')
        (self.work/'extra.c').write_text('int extra(void) { return 2; }\n')
        for lto in ([], ['-flto=thin']):
            for source in ('version', 'extra'):
                result = self.command(['-O2', *lto, '-c', source+'.c',
                                       '-o', source+'.o'], False)
                self.assertEqual(result.returncode, 0, result.stderr)
            archive = self.work/'extra.a'
            archive.unlink(missing_ok=True)
            subprocess.run(['llvm-ar', 'rcs', str(archive), 'extra.o'],
                           cwd=self.work, env=self.env, check=True)
            for extra, profile in [('extra.o', ['-fprofile-update=atomic',
                                                 '-fprofile-generate=profiles']),
                                   ('extra.a', [])]:
                with self.subTest(lto=lto, extra=extra):
                    arguments = ['-O2', *lto, *profile, '-fuse-ld=lld',
                                 'main.c', 'version.o', extra, '-o', 'program']
                    for reused in (False, True):
                        (self.work/'program').unlink(missing_ok=True)
                        result = self.command(arguments, reused)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        subprocess.run([str(self.work/'program')], cwd=self.work,
                                       check=True, capture_output=True)
            # An archive really is unused during compilation without a link.
            result = self.command(['-O2', *lto, '-c', 'main.c', str(archive),
                                   '-o', 'compiled.o'])
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue((self.work/'compiled.o').exists())

    def test_resident_linker_reports_success_and_failure(self):
        self.start_local()
        self.env['DISTCC_VERBOSE'] = '0'
        (self.work/'main.c').write_text('int main(void) { return 0; }\n')
        cases = [
            ['-Wl,--version'], ['-Wl,--help'],
            ['main.c', '-Wl,--no-such-distcc-option', '-o', 'program'],
            ['main.c', '-o', 'program'],
            ['-Wl,--version'],
        ]
        for arguments in cases:
            with self.subTest(arguments=arguments):
                native = self.command(['-fuse-ld=lld', *arguments], False)
                result = self.command(['-fuse-ld=lld', *arguments])
                self.assertEqual(result.returncode, native.returncode, result.stderr)
                self.assertEqual(result.stdout, native.stdout)
                if '--no-such-distcc-option' in ' '.join(arguments):
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(b'unknown argument', result.stderr)
                elif 'main.c' in arguments:
                    subprocess.run([str(self.work/'program')], check=True)

    def test_parallel_commands_and_cancellation(self):
        self.start_local()
        # Input blocks inside the actual cc1, not a stand-in compiler.
        process = subprocess.Popen([str(self.build/'distcc'),self.compiler,'-E','-x','c','-'],
                                   cwd=self.work,env=self.env,stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        def stop():
            if process.poll() is None: process.kill()
            process.communicate(timeout=5)
        self.addCleanup(stop)
        deadline = time.monotonic()+10
        children = []
        helper = 0
        while not children:
            log = (self.work/'client.log').read_text() if (self.work/'client.log').exists() else ''
            match = re.search(r'started local compiler libraries pid=(\d+)',log)
            if match:
                helper = int(match[1])
                children = Path(f'/proc/{helper}/task/{helper}/children').read_text().split()
            self.assertLess(time.monotonic(),deadline,log)
            time.sleep(.01)
        def preprocess(index):
            result = self.command(['-E','-P','-x','c','-',f'-DVALUE={index}'], input=b'VALUE\n')
            self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(result.stdout.strip(),str(index).encode())
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(preprocess,range(12)))
        process.kill(); process.communicate(timeout=5)
        deadline = time.monotonic()+5
        while Path(f'/proc/{helper}/task/{helper}/children').read_text().strip():
            self.assertLess(time.monotonic(),deadline,'cancelled compiler remains alive')
            time.sleep(.01)
        # Cache replaces a dead helper, while the following real command works.
        os.kill(helper,signal.SIGKILL)
        deadline = time.monotonic()+5
        while Path(f'/proc/{helper}/stat').exists():
            if Path(f'/proc/{helper}/stat').read_text().rsplit(')',1)[1].split()[0] == 'Z': break
            self.assertLess(time.monotonic(),deadline)
            time.sleep(.01)
        result = self.command(['-E','-P','-x','c','-'],input=b'17\n')
        self.assertEqual(result.returncode,0,result.stderr)
        self.assertEqual(result.stdout.strip(),b'17')

    def test_driver_aliases_share_libraries_and_preserve_language(self):
        self.start_local()
        cxx = shutil.which('clang++')
        if not cxx or not os.path.samefile(self.compiler, cxx):
            self.skipTest('C and C++ driver aliases of one executable required')
        (self.work/'input.c').write_text('')
        for compiler, is_cxx in ((self.compiler, False), (cxx, True)):
            self.compiler = compiler
            arguments = ['-E', '-dM', 'input.c']
            native = self.command(arguments, False, input=b'')
            reused = self.command(arguments, input=b'')
            self.assertEqual(native.returncode, 0, native.stderr)
            self.assertEqual((native.returncode, native.stdout),
                             (reused.returncode, reused.stdout), reused.stderr)
            self.assertEqual(b'#define __cplusplus ' in reused.stdout, is_cxx)
        log = (self.work/'client.log').read_text()
        self.assertEqual(log.count('started local compiler libraries'), 1)
        self.assertEqual(log.count('reused local compiler libraries'), 2)

    def test_codegen_uses_spare_leases_and_preserves_result(self):
        self.check_codegen(False)

    def test_codegen_preserves_warning_option_errors(self):
        self.start_local()
        saved = dict(self.env)
        self.start_broker(self.host(0, f',tcp,stats={self.stats_ports[0]}'), name='diagnostics')
        saved.update({key: self.env[key] for key in ('DISTCC_HOSTS', 'DISTCC_BROKER')})
        self.env = saved
        (self.work/'source.c').write_text('int value(void) { return 42; }\n')
        valid = self.command(['-c', 'source.c', '-o', 'source.o'])
        self.assertEqual(valid.returncode, 0, valid.stderr)
        self.assertIn(b'distcc codegen plan:', valid.stderr)
        for flags in (['-Werror=unknown-warning-option', '-Wdistcc-unknown-warning'],
                      ['-Werror', '-Wdistcc-unknown-warning']):
            with self.subTest(flags=flags):
                results = []
                for reused in (False, True):
                    (self.work/'source.o').unlink(missing_ok=True)
                    result = self.command(['-c', 'source.c', *flags, '-o', 'source.o'], reused)
                    results.append((result.returncode, (self.work/'source.o').exists()))
                    self.assertIn(b'error: unknown warning option', result.stderr)
                self.assertEqual(results[0], (1, False))
                self.assertEqual(results[1], results[0])

    def test_codegen_shared_library_preserves_local_calls(self):
        self.check_codegen(False, shared_flags=['-fPIC', '-fno-semantic-interposition'])

    def test_codegen_shared_library_preserves_interposition(self):
        self.check_codegen(False, shared_flags=['-fPIC', '-fsemantic-interposition'])

    @unittest.skipUnless(os.uname().machine in ('x86_64', 'i686'), 'x86 target required')
    def test_codegen_32bit_shared_library_preserves_local_calls(self):
        self.check_codegen(False, shared_flags=['-m32', '-fPIC', '-fno-semantic-interposition'])

    def test_codegen_selects_the_fastest_predicted_partition_count(self):
        self.start_local()
        header = self.build/'src/clang/clang_codegen.h'
        (self.work/'plan.cc').write_text(f'#include "{header}"\n' + '''
int main() {
    // Both 4 and 5 parts cost .45s; prefer the smaller resource footprint.
    // Sixteen parts still beat serial (0.8625s), but are not the best choice.
    if (dcc_codegen_parallelism(1., .05, 16, true) != 4) return 1;
    if (dcc_codegen_parallelism(1., .05, 3, true) != 3) return 2;
    if (dcc_codegen_parallelism(1., .25, 16, true) != 1) return 3;
    if (dcc_codegen_parallelism(0., 0., 16, false) != 1) return 4;
    if (dcc_codegen_parallelism(1., 0., 16, false) != 2) return 5;
    if (dcc_codegen_parallelism(1., 0., 1, false) != 1) return 6;
    if (dcc_codegen_parallelism(1., 0., 16, true) != 16) return 7;
    return 0;
}
''')
        result = self.command(['--driver-mode=g++', '-std=c++17', 'plan.cc', '-o', 'plan'])
        self.assertEqual(result.returncode, 0, result.stderr)
        checked = subprocess.run([str(self.work/'plan')], cwd=self.work)
        self.assertEqual(checked.returncode, 0)

    def test_native_cpu_feedback_is_per_job(self):
        self.start_local()
        self.base_env['DISTCC_VERBOSE'] = '1'
        saved = dict(self.env)
        self.start_broker(self.host(0, f',tcp,stats={self.stats_ports[0]}'), name='usage')
        saved.update({key: self.env[key] for key in ('DISTCC_HOSTS', 'DISTCC_BROKER')})
        self.env = saved
        # Compile different amounts of real work in the same resident helper.
        # Its accumulated CPU counter must not be charged to the second job.
        (self.work/'large.c').write_text('\n'.join(
            f'unsigned f{i}(unsigned x) {{ for (unsigned j=0;j<100;j++) x=x*33+j+{i}; return x; }}'
            for i in range(800)))
        (self.work/'small.c').write_text('int answer(void) { return 42; }\n')
        for name in ('large', 'small'):
            result = self.command(['-O2', '-c', name+'.c', '-o', name+'.o'])
            self.assertEqual(result.returncode, 0, result.stderr)
        deadline = time.monotonic()+3
        while True:
            cpu = [float(value) for value in re.findall(r'job cost: .* cpu=([0-9.]+)',
                                                       (self.work/'usage.log').read_text())]
            if len(cpu) == 2: break
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.01)
        self.assertGreater(cpu[1], 0)
        self.assertLess(cpu[1], cpu[0])
        self.assertEqual((self.work/'client.log').read_text().count('started local compiler libraries'), 1)

    def test_codegen_finishes_when_no_extra_cpu_is_available(self):
        self.check_codegen(True)

    def test_codegen_without_diagnostics_preserves_result(self):
        self.check_codegen(True, verbose=False)

    def test_disabled_verbose_preserves_compiler_diagnostics(self):
        self.start_local()
        (self.work/'conftest.c').write_text(
            'int value;\nint read_value(void) { return value; }\n')
        (self.work/'warning.c').write_text('#warning keep this diagnostic\n')
        (self.work/'error.c').write_text('#error keep this error\n')
        # Libtool rejects PIC and -c -o support if successful probes emit
        # unexpected stderr. Exercise both prepared input and resident driver
        # jobs, including environment changes on the same compiler worker.
        for verbose in ('1', '0', '', None):
            if verbose is None:
                self.env.pop('DISTCC_VERBOSE', None)
            else:
                self.env['DISTCC_VERBOSE'] = verbose
            for mode in ([], ['-m32']):
                for action in (['-c', '-o', 'conftest.o'],
                               ['-shared', '-fuse-ld=lld', '-o', 'conftest.so']):
                    with self.subTest(verbose=verbose, mode=mode, action=action):
                        arguments = [*mode, '-O2', '-fPIC', '-DPIC', 'conftest.c', *action]
                        native = self.command(arguments, False)
                        if mode and native.returncode:
                            self.skipTest('native compiler lacks 32-bit support: ' + native.stderr.decode())
                        self.assertEqual(native.returncode, 0, native.stderr)
                        self.assertEqual(native.stderr, b'')
                        (self.work/action[-1]).unlink()
                        result = self.command(arguments)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertGreater((self.work/action[-1]).stat().st_size, 0)
                        if verbose == '1' and action[0] == '-c':
                            self.assertIn(b'distcc compiler phases:', result.stderr)
                            self.assertIn(b'distcc codegen plan:', result.stderr)
                        elif verbose != '1':
                            self.assertEqual(result.stderr, native.stderr)
            for source, diagnostic, success in (('warning.c', b'warning:', True),
                                                 ('error.c', b'error:', False)):
                with self.subTest(verbose=verbose, source=source):
                    result = self.command(['-c', source, '-o', 'diagnostic.o'])
                    self.assertEqual(result.returncode == 0, success, result.stderr)
                    self.assertIn(diagnostic, result.stderr)

    def test_codegen_cpp_preserves_exceptions_and_static_initialization(self):
        self.check_codegen(False, True)

    def test_codegen_with_alternate_installed_llvm(self):
        compiler = shutil.which('clang-22')
        if not compiler: self.skipTest('alternate LLVM release unavailable')
        self.check_codegen(False, compiler=compiler)

    def test_codegen_does_not_publish_failed_assembly(self):
        self.start_local()
        (self.work/'broken.c').write_text('void f(void) { __asm__("not_a_distcc_instruction"); }\n')
        for reused in (False, True):
            result = self.command(['-c', 'broken.c', '-o', 'broken.o'], reused)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b'error:', result.stderr)
            self.assertFalse((self.work/'broken.o').exists())

    def test_codegen_partition_failure_releases_leases(self):
        self.check_codegen(False)
        source = self.work/'codegen.c'
        valid = source.read_text()
        # Keep the same substantial partitionable module as the successful
        # invocation, but make every backend fail in its assembler.
        source.write_text(valid.replace('for (unsigned j=0;',
                          '__asm__("not_a_distcc_instruction"); ' * 512 + 'for (unsigned j=0;'))
        (self.work/'codegen.o').unlink()
        failed = self.command(['-O3', '-c', 'codegen.c', '-o', 'codegen.o'])
        self.assertNotEqual(failed.returncode, 0, failed.stderr)
        self.assertIn(b'cannot emit LLVM partition', failed.stderr)
        self.assertFalse((self.work/'codegen.o').exists())
        self.assertFalse(list(self.work.glob('distcc-codegen*')))
        source.write_text(valid)
        result = self.command(['-O3', '-c', 'codegen.c', '-o', 'codegen.o'])
        self.assertEqual(result.returncode, 0, result.stderr)
        # Profitability learning may now prefer serial execution. Check the
        # actual lease pool, independently of that advisory choice.
        leases = [self.request(15) for _ in range(4)]
        for lease in leases: self.assertEqual(self.receive(lease), (0, 1, []))

    def check_codegen(self, occupied, cpp=False, compiler=None, verbose=True, shared_flags=None):
        self.start_local()
        if compiler: self.compiler = compiler
        if cpp:
            cxx = shutil.which('clang++')
            if not cxx: self.skipTest('C++ driver required')
            self.compiler = cxx
        saved = dict(self.env)
        # These tests exercise compiler isolation and spare-lease ownership,
        # not host-load estimation. A desktop's unrelated CPU load must not
        # remove the lanes required to reach the parallel backend under test.
        capacity = self.peer(stats_response(cpus=4, jobs=4, cores=4))
        self.start_broker(self.host(0, f',tcp,stats={capacity.port}'), name='codegen')
        saved.update({key: self.env[key] for key in ('DISTCC_HOSTS', 'DISTCC_BROKER')})
        self.env = saved
        if not verbose:
            self.env.pop('DISTCC_VERBOSE', None)
        if occupied:
            for _ in range(3):
                self.assertEqual(self.receive(self.request(15)), (0, 1, []))
        source = self.work/'codegen.c'
        source.write_text('#include <stdio.h>\nstatic unsigned value = 7;\n'
                          '_Thread_local unsigned thread_value = 3;\n' +
                          '\n'.join(f'__attribute__((noinline)) unsigned f{i}(unsigned n) {{ '
                                    f'for (unsigned j=0;j<100;j++) n=(n*33+{i}+value)^thread_value; return n; }}'
                                    for i in range(8)) +
                          '\nint main(void) { for (unsigned i=0;i<20;i++) printf("%u\\n", ' +
                          '+'.join(f'f{i}(i)' for i in range(8)) + '); return 0; }\n')
        if cpp:
            source.write_text('#include <vector>\nstatic std::vector<unsigned> values{4, 8, 12};\n' +
                              source.read_text().replace('_Thread_local', 'thread_local')
                              .replace('return n; }', 'try { if (n&1) throw n; return n+values[0]; } '
                                       'catch (unsigned v) { return v+values[1]; } }'))
        flags = shared_flags or []
        if shared_flags:
            source.write_text(source.read_text().replace('int main(void)', 'int entry(void)'))
            (self.work/'main.c').write_text('unsigned f1(unsigned n) { return n + 9001; }\n'
                                          'int entry(void); int main(void) { return entry(); }\n')
        # The first serial job supplies measured codegen cost to the shared
        # compiler parent. No guessed throughput or fixed size cutoff is used.
        warm = self.command([*flags, '-O3', '-c', 'codegen.c', '-o', 'codegen.o'])
        self.assertEqual(warm.returncode, 0, warm.stderr)
        expected = None
        for reused in (False, True):
            result = self.command([*flags, '-O3', '-g', '-ffunction-sections', '-fdata-sections',
                                   '-MMD', '-MF', 'codegen.d', '-c', 'codegen.c', '-o', 'codegen.o'], reused)
            self.assertEqual(result.returncode, 0, result.stderr)
            link_input = ['codegen.o']
            if shared_flags:
                linked = subprocess.run([self.compiler, *flags, '-fuse-ld=lld', '-shared',
                                         '-Wl,-z,text', 'codegen.o', '-o', 'libcodegen.so'],
                                        cwd=self.work, capture_output=True)
                self.assertEqual(linked.returncode, 0, linked.stderr)
                link_input = ['main.c', '-L.', '-lcodegen', '-Wl,-rpath,$ORIGIN']
            subprocess.run([self.compiler, *flags, *link_input, '-o', 'codegen'], cwd=self.work,
                           capture_output=True, check=True)
            actual = (subprocess.check_output([str(self.work/'codegen')]),
                      (self.work/'codegen.d').read_bytes())
            if shared_flags:
                symbols = subprocess.check_output(['nm', '-D', '--defined-only', '--format=posix',
                                                   'libcodegen.so'], cwd=self.work, text=True)
                actual += (sorted(tuple(line.split()[:2]) for line in symbols.splitlines()),)
            if expected is None: expected = actual
            else: self.assertEqual(actual, expected)
        self.assertEqual(b'distcc codegen:' in result.stderr, not occupied,
                         result.stderr.decode() + (self.work/'client.log').read_text())
        if not occupied:
            self.assertIn(b'distcc codegen: 2 parts', result.stderr)
        traces = [json.loads(line.removeprefix(b'distcc compiler phases: '))
                  for line in result.stderr.splitlines()
                  if line.startswith(b'distcc compiler phases: ')]
        if not verbose:
            self.assertFalse(traces)
            return
        self.assertEqual(len(traces), 1, result.stderr.decode())
        trace = traces[0]
        self.assertTrue(trace['source'].endswith('codegen.c'))
        self.assertGreater(trace['unfinalized_instructions'], 0)
        self.assertGreater(trace['optimized_instructions'], 0)
        self.assertEqual([phase['name'] for phase in trace['phases']],
                         ['frontend', 'finalize_optimize', 'ir_cleanup', 'codegen'])
        self.assertEqual(sum(phase['wall_ns'] for phase in trace['phases']),
                         trace['end_ns'] - trace['start_ns'])
        for phase in trace['phases']:
            self.assertGreater(phase['wall_ns'], 0)
            self.assertGreater(phase['cpu_ns'], 0)

    def test_available_frontend_releases(self):
        self.start_local()
        (self.work/'source.c').write_text('int value;\n')
        (self.work/'source.S').write_text('.text\n')
        for directory in self.build.glob('distcc-clang-[0-9]*'):
            compiler = shutil.which(directory.name.removeprefix('distcc-'))
            if not compiler: continue
            self.compiler = compiler
            for args in (['-E','-dM','source.c'], ['-c','source.S','-o','out'],
                         ['-c','source.c','-fno-such-distcc-option']):
                with self.subTest(compiler=compiler,args=args):
                    native = self.command(args,False)
                    reused = self.command(args)
                    self.assertEqual((native.returncode,native.stdout),(reused.returncode,reused.stdout))

    def test_auto_pch_forced_visibility_on_extern_declarations(self):
        capacity = self.peer(stats_response(cpus=4, jobs=4, cores=4))
        host = self.host(0, f',tcp,stats={capacity.port}')
        self.start_local(host)
        compiler = shutil.which('clang++')
        if not compiler:
            self.skipTest('clang++ unavailable')
        self.compiler = compiler
        self.env.update(DISTCC_HOSTS=host, DISTCC_PCH_DIR=str(self.work/'pch'),
                        DISTCC_PCH_VERBOSE='1', DISTCC_PCH_MIN_MS='0')
        config = self.work/'config.h'
        config.write_text('#if 0\n#include "never.h"\n#endif\n#define FIELD_TYPE int\n')
        for name in ('hidden.h', 'also-hidden.h'):
            (self.work/name).write_text('#pragma GCC visibility push(hidden)\n')
        (self.work/'wrapper.h').write_text(
            '#pragma once\n#pragma GCC system_header\n#pragma GCC visibility push(default)\n'
            'extern "C" { extern const S wrapped_sym; }\n#pragma GCC visibility pop\n')
        (self.work/'base.h').write_text(
            '#pragma once\nstruct S { FIELD_TYPE value; };\n'
            'extern "C" { extern const S base_sym; }\n#include "wrapper.h"\n')
        (self.work/'dir.h').write_text(
            '#pragma once\nextern "C" { extern const S dir_sym; }\n')

        def symbols(obj):
            table = subprocess.check_output(['readelf', '-Ws', obj], text=True)
            return {row[-1]: row[4:7] for line in table.splitlines()
                    if (row := line.split()) and row[-1].endswith('_sym')}

        for default, push_first in [('default', False), ('default', True), ('hidden', True)]:
            with self.subTest(language_visibility=default, push_first=push_first):
                flags = ['-fPIC', '-fvisibility=' + default, '-I', str(self.work)]
                for i in range(6):
                    # Distinct include paths seed only the base. Then train one
                    # directory on an additional header while consuming that base.
                    directory = self.work/(f'seed{i}' if i < 3 else 'module')
                    directory.mkdir(exist_ok=True)
                    src = directory/f'tu{i}.cpp'
                    body = '#include "base.h"\n'
                    if i >= 3:
                        body += ('#include "dir.h"\nextern "C" { extern const S main_sym; }\n'
                                 'const S *refs[] = {&base_sym, &wrapped_sym, &dir_sym, &main_sym};\n')
                    src.write_text(body)
                    hidden = self.work/('hidden.h' if i < 3 else 'also-hidden.h')
                    first, second = (hidden, config) if push_first else (config, hidden)
                    args = [*flags, '-include', first, '-include', second, '-I', directory, '-c', src]
                    obj = src.with_suffix('.o')
                    res = self.command([*args, '-o', str(obj)])
                    self.assertEqual(res.returncode, 0, res.stderr)
                    if i not in (3, 5):
                        continue
                    hit = rb'hit base=b_' if i == 3 else rb'hit dir=d_\S+ \(chained\)'
                    self.assertRegex(res.stderr, hit)
                    native = src.with_suffix('.native.o')
                    self.command([*args, '-o', str(native)], reused=False, check=True)
                    expected = {name: ['GLOBAL', 'HIDDEN', 'UND']
                                for name in ('base_sym', 'dir_sym', 'main_sym')}
                    expected['wrapped_sym'] = ['GLOBAL', 'DEFAULT', 'UND']
                    self.assertEqual(symbols(native), expected)
                    self.assertEqual(symbols(obj), expected)

        # Warm a PCH with the declaration before the push, then move the
        # push ahead of it. A transitive forced declaration has the same risk.
        decl = self.work/'decl.h'
        decl.write_text('#pragma once\nextern "C" int forced_sym;\n')
        nested = self.work/'nested.h'
        nested.write_text('#include "decl.h"\n')
        hidden = self.work/'hidden.h'
        (self.work/'shared.h').write_text('#pragma once\nstruct Shared {};\n')
        for header in (decl, nested):
            for push_first in (False, True):
                first, second = (hidden, header) if push_first else (header, hidden)
                for i in range(3):
                    src = self.work/f'forced{i}.cpp'
                    src.write_text('#include "shared.h"\nint *ref() { return &forced_sym; }\n')
                    args = ['-include', first, '-include', second, '-c', src, '-o', src.with_suffix('.o')]
                    res = self.command(args)
                    self.assertEqual(res.returncode, 0, res.stderr)
                    visibility = 'HIDDEN' if push_first else 'DEFAULT'
                    self.assertEqual(symbols(src.with_suffix('.o'))['forced_sym'], ['GLOBAL', visibility, 'UND'])
                    if push_first:
                        self.assertNotIn(b'distcc pch: hit', res.stderr)
                        if i == 2:
                            self.assertIn(b'forced_decl_after_push', res.stderr)
                    elif i == 2:
                        self.assertIn(b'distcc pch: hit dir=', res.stderr)

    def seed_pch_hierarchy(self):
        capacity = self.peer(stats_response(cpus=4, jobs=4, cores=4))
        host = self.host(0, f',tcp,stats={capacity.port}')
        self.start_local(host)
        self.compiler = shutil.which('clang++')
        if not self.compiler:
            self.skipTest('clang++ unavailable')
        self.cache = self.work/'pch'
        self.env.update(DISTCC_HOSTS=host, DISTCC_PCH_DIR=str(self.cache),
                        DISTCC_PCH_VERBOSE='1', DISTCC_PCH_MIN_MS='0')
        # Dropping the outer header during refinement retains a substantial
        # shared inner header and necessarily produces a different AST.
        for name, inner, count in [('common', None, 600), ('base', 'common', 100),
                                   ('part', None, 400), ('sub', 'part', 80), ('dir', None, 40)]:
            contents = '#pragma once\n' + (f'#include "{inner}.h"\n' if inner else '')
            (self.work/f'{name}.h').write_text(contents + ''.join(
                f'struct {name}_{i} {{ int value; }};\n' for i in range(count)))
        for i in range(4):
            self.compile_pch_case(f'seed/{i}', 'seed', ['base'])
        for i in range(5):
            hit = self.compile_pch_case(f'module/{i}', 'seed', ['base', 'sub'])
        self.assertIn(b'distcc pch: hit sub=', hit)
        self.assertIn(b'(chained)', hit)
        base_meta, = self.cache.glob('b_*.meta')
        base, _ = self.pch_paths(base_meta)
        children = [p for p in self.cache.glob('s_*.meta') if self.pch_paths(p)[1] == base]
        child_meta, = children
        return base_meta, base, child_meta

    def compile_pch_case(self, directory, name, headers, extra=(), env=None):
        directory = self.work/directory
        directory.mkdir(parents=True, exist_ok=True)
        src = directory/(name + '.cpp')
        src.write_text(''.join(f'#include "{h}.h"\n' for h in headers) +
                       ''.join(f'static_assert(sizeof({h}_0) == sizeof(int));\n' for h in headers) +
                       'int result() { return 42; }\n')
        dep = src.with_suffix('.d')
        result = subprocess.run([self.build/'distcc', self.compiler, '-I', directory, '-I', self.work,
                                 *extra, '-MD', '-MF', dep, '-c', src, '-o', src.with_suffix('.o')],
                                env=self.env if env is None else env, cwd=self.work,
                                capture_output=True, timeout=45)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotRegex(result.stderr, rb'is out of date|unable to read PCH file')
        dependencies = dep.read_text()
        self.assertNotIn('.pch', dependencies)
        for header in headers:
            self.assertIn(header + '.h', dependencies)
        return result.stderr

    @staticmethod
    def pch_paths(meta):
        data = meta.read_bytes()
        offset = 16  # magic, format version and digest precede two length-prefixed paths
        paths = []
        for _ in range(2):
            length, = struct.unpack_from('=I', data, offset)
            offset += 4
            paths.append(os.fsdecode(data[offset:offset + length]))
            offset += length
        return meta.parent/paths[0], Path(paths[1]) if paths[1] else None

    def test_auto_pch_inflight_chained_refinement(self):
        base_meta, old_base, child_meta = self.seed_pch_hierarchy()
        old_child, parent = self.pch_paths(child_meta)
        self.assertEqual(parent, old_base)
        old_stat = old_base.stat()
        self.env['DISTCC_PCH_CACHE_MB'] = '64'
        sidecars = [child_meta.with_suffix(ext) for ext in ('.obs', '.lock')]
        self.assertTrue(all(p.is_file() for p in sidecars))

        # Stop the actual frontend on its hit diagnostic, after prepare has
        # selected the child and before Clang opens it for the final action.
        library = self.work/'barrier.so'
        subprocess.run([self.compiler, '-shared', '-fPIC', '-x', 'c', '-', '-o', library],
                       input=b'''
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
ssize_t write(int fd, const void *data, size_t len) {
    const char marker[] = "distcc pch: hit sub=";
    if (fd == STDERR_FILENO && memmem(data, len, marker, sizeof(marker)-1)) {
        struct sockaddr_un addr = { .sun_family = AF_UNIX };
        const char *path = getenv("PCH_TEST_BARRIER");
        int sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        char resume;
        if (!path || strlen(path) >= sizeof(addr.sun_path) || sock < 0) _exit(90);
        strcpy(addr.sun_path, path);
        if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) || read(sock, &resume, 1) != 1)
            _exit(91);
        close(sock);
    }
    return syscall(SYS_write, fd, data, len);
}
''', check=True)
        helper = self.work/'barrier-clang'
        helper.write_text('#!/bin/sh\nexport LD_PRELOAD=' + shlex.quote(str(library)) +
                          '\nexec ' + shlex.quote(str(self.build/'distcc-clang')) + ' "$@"\n')
        helper.chmod(0o755)
        gate = str(self.work/'gate')
        paused_env = dict(self.env, DISTCC_CLANG_DRIVER=str(helper), PCH_TEST_BARRIER=gate)
        with socket.socket(socket.AF_UNIX) as listener, concurrent.futures.ThreadPoolExecutor(1) as pool:
            listener.bind(gate)
            listener.listen()
            listener.settimeout(15)
            consumer = pool.submit(self.compile_pch_case, 'module/paused', 'consume',
                                   ['base', 'sub'], env=paused_env)
            conn, _ = listener.accept()
            with conn:
                for pinned in (old_base, old_child):
                    with pinned.open('rb') as f, self.assertRaises(BlockingIOError):
                        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                for i in range(4):
                    refined = self.compile_pch_case(f'refine/{i}', 'miss', ['common'])
                self.assertIn(b'distcc pch: built stem=b_', refined)
                new_base, _ = self.pch_paths(base_meta)
                self.assertNotEqual(old_base, new_base)
                self.assertNotEqual(old_stat.st_size, new_base.stat().st_size)
                self.assertNotEqual(old_stat.st_mtime_ns, new_base.stat().st_mtime_ns)
                hit = self.compile_pch_case('fresh/reader', 'consume', ['common'])
                self.assertIn(b'distcc pch: hit base=', hit)
                self.publish_unrelated_pch(0)
                self.assertEqual(self.pch_paths(child_meta), (old_child, old_base))
                self.assertEqual((old_base.stat().st_size, old_base.stat().st_mtime_ns),
                                 (old_stat.st_size, old_stat.st_mtime_ns))
                conn.sendall(b'x')
            self.assertIn(b'(chained)', consumer.result())
        self.publish_unrelated_pch(1)
        self.assertLess(sum(p.stat().st_blocks * 512 for p in self.cache.iterdir()), 16 << 20)
        self.assertFalse(old_base.exists())
        for path in [old_child, child_meta, *sidecars]:
            self.assertFalse(path.exists(), path)
        self.assertEqual(self.pch_paths(base_meta)[0], new_base)
        self.assertTrue(new_base.is_file())
        self.assert_pch_links()

    def publish_unrelated_pch(self, group):
        for i in range(3):
            result = self.compile_pch_case('pressure', f'{group}_{i}', ['common'], [f'-DGROUP={group}'])
        self.assertIn(b'built stem=d_', result)

    def assert_pch_links(self):
        for meta in self.cache.glob('*.meta'):
            pch, parent = self.pch_paths(meta)
            self.assertTrue(pch.is_file(), meta)
            if parent:
                self.assertTrue(parent.is_file(), meta)

    def test_auto_pch_parallel_refinement_and_pruning(self):
        base_meta, base, child_meta = self.seed_pch_hierarchy()
        child, _ = self.pch_paths(child_meta)
        self.env['DISTCC_PCH_CACHE_MB'] = '2'
        # Accumulate misses, then release multiple would-be refiners at once.
        with concurrent.futures.ThreadPoolExecutor(6) as pool:
            for root, headers, meta, old in [('module', ['base', 'part'], child_meta, child),
                                              ('refine', ['common'], base_meta, base)]:
                for i in range(3):
                    self.compile_pch_case(f'{root}/miss{i}', 'train', headers)
                jobs = [pool.submit(self.compile_pch_case, f'{root}/race{i}', 'compile', headers)
                        for i in range(8)]
                results = [job.result() for job in jobs]
                self.assertEqual(sum(b'built stem=' + meta.stem.encode() in r for r in results), 1)
                self.assertNotEqual(self.pch_paths(meta)[0], old)
            jobs, writers = [], []
            for group in range(10):
                # Each directory publishes its own leaf, while other workers
                # consume/refine entries in the same quota domain.
                for i in range(2):
                    self.compile_pch_case(f'pressure/{group}', f'train{i}', ['common', 'dir'],
                                          [f'-DGROUP={group}'])
                writers.append(pool.submit(self.compile_pch_case, f'pressure/{group}', 'build',
                                           ['common', 'dir'], [f'-DGROUP={group}']))
                for i in range(4):
                    jobs.append(pool.submit(self.compile_pch_case, f'module/{i}', f'run{group}',
                                            ['common', 'part'] if i % 2 else ['base', 'sub']))
            for job in jobs:
                job.result()
            stems = set()
            for writer in writers:
                match = re.search(rb'built stem=(d_\S+)', writer.result())
                self.assertIsNotNone(match)
                stems.add(match[1].decode())
            self.assertTrue(any(not (self.cache/(stem + '.meta')).exists() for stem in stems),
                            'quota pressure must evict a published, independent directory entry')
        self.assertFalse(base.exists())
        self.assert_pch_links()

    def test_auto_pch_shared_root_quota_and_obs_eviction(self):
        capacity = self.peer(stats_response(cpus=4, jobs=4, cores=4))
        host = self.host(0, f',tcp,stats={capacity.port}')
        self.start_local(host)
        self.compiler = shutil.which('clang++')
        if not self.compiler:
            self.skipTest('clang++ unavailable')
        self.cache = self.work / 'pch'
        self.cache.mkdir(mode=0o700)
        sibling = self.cache / '0123456789abcdef'
        sibling.mkdir(mode=0o700)
        old_time = time.time() - 120
        stale_obs_1 = sibling / 'b_deadbeef00000001.obs'
        stale_obs_2 = sibling / 'd_deadbeef00000002_none.obs'
        stale_lock = sibling / 'b_orphan00000003.lock'
        for path in (stale_obs_1, stale_obs_2):
            path.write_bytes(b'X' * (768 * 1024))
            os.utime(path, (old_time, old_time))
        stale_lock.write_bytes(b'')
        os.utime(stale_lock, (old_time, old_time))
        (self.work / 'common.h').write_text('#pragma once\nstruct common_0 { int value; };\n')
        self.env.update(DISTCC_HOSTS=host, DISTCC_PCH_DIR=str(self.cache),
                        DISTCC_PCH_CACHE_MB='1', DISTCC_PCH_VERBOSE='1', DISTCC_PCH_MIN_MS='0')
        # A single compile only updates .obs (no PCH build), yet must enforce
        # the shared root budget across sibling buckets and evict stale .obs/.lock.
        self.compile_pch_case('obs_only', 'tu0', ['common'])
        total_bytes = sum(p.stat().st_blocks * 512 for p in self.cache.rglob('*') if p.is_file())
        self.assertLessEqual(total_bytes, 1 << 20)
        self.assertFalse(stale_obs_1.exists() and stale_obs_2.exists())
        self.assertFalse(stale_lock.exists())

    def test_auto_pch_soundness_and_visibility(self):
        capacity = self.peer(stats_response(cpus=4, jobs=4, cores=4))
        host = self.host(0, f',tcp,stats={capacity.port}')
        self.start_local(host)
        self.env['DISTCC_HOSTS'] = host
        clangxx = shutil.which('clang++')
        if not clangxx:
            self.skipTest('clang++ unavailable')
        self.compiler = clangxx
        pch_dir = self.work / 'pch'
        pch_dir.mkdir(mode=0o700)
        hidden = self.work / 'hidden.h'
        hidden.write_text('/* forced hidden */\n#pragma GCC visibility push(hidden)\n')
        hdr = self.work / 'shared.h'
        hdr.write_text('#ifndef SHARED_H\n#define SHARED_H\n'
                       '#ifdef ALT_VAL\nstatic inline int shared_val() { return 99; }\n'
                       '#else\nstatic inline int shared_val() { return 7; }\n#endif\n'
                       '#endif\n')
        self.env.update(DISTCC_PCH_DIR=str(pch_dir), DISTCC_PCH_VERBOSE='1', DISTCC_PCH_MIN_MS='0')
        for i in range(4):
            src = self.work / f'tu{i}.cpp'
            src.write_text(f'#include "shared.h"\nint fn{i}() {{ return shared_val() + {i}; }}\n')
            res = self.command(['-O2', '-include', str(hidden), '-MD', '-MF', str(self.work / f'tu{i}.d'),
                                '-c', str(src), '-o', str(self.work / f'tu{i}.o')])
            self.assertEqual(res.returncode, 0, res.stderr)
            if i == 2:
                self.assertIn(b'distcc pch: built', res.stderr)
                self.assertIn(b'distcc pch: hit dir=', res.stderr)
            elif i == 3:
                self.assertIn(b'distcc pch: hit dir=', res.stderr)
            dep = (self.work / f'tu{i}.d').read_text()
            self.assertNotIn('.pch', dep)
            self.assertIn('shared.h', dep)
        # Visibility pragma must be preserved on PCH-compiled symbols.
        readelf = shutil.which('llvm-readelf') or shutil.which('readelf')
        if readelf:
            syms = subprocess.check_output([readelf, '-Ws', str(self.work / 'tu3.o')], text=True)
            fn3_line = next(l for l in syms.splitlines() if '_Z3fn3v' in l)
            self.assertIn('HIDDEN', fn3_line)
        # Macro conflict before #include must bypass PCH and preserve semantics.
        conflict = self.work / 'conflict.cpp'
        conflict.write_text('#define ALT_VAL 1\n#include "shared.h"\nint main() { return shared_val() == 99 ? 0 : 1; }\n')
        res = self.command(['-O2', '-include', str(hidden), '-c', str(conflict),
                            '-o', str(self.work / 'conflict.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn(b'distcc pch: hit', res.stderr)
        # Symbol-renaming macro (not #ifdef-tested in header, e.g. nssrenam.h) must bypass PCH.
        rename_src = self.work / 'rename.cpp'
        rename_src.write_text('#define shared_val __renamed_shared_val\n#include "shared.h"\n'
                              'int call_renamed() { return __renamed_shared_val(); }\n')
        res = self.command(['-O2', '-include', str(hidden), '-c', str(rename_src),
                            '-o', str(self.work / 'rename.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn(b'distcc pch: hit', res.stderr)
        # Scoped macro matching a PCH identifier (#define + #undef before #include) still hits.
        scoped = self.work / 'scoped.cpp'
        scoped.write_text('#define shared_val tmp_val\n#undef shared_val\n#include "shared.h"\n'
                          'int call_scoped() { return shared_val(); }\n')
        res = self.command(['-O2', '-include', str(hidden), '-c', str(scoped),
                            '-o', str(self.work / 'scoped.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn(b'distcc pch: hit dir=', res.stderr)
        # State-altering #pragma pack before PCH root must bypass PCH.
        packed = self.work / 'packed.cpp'
        packed.write_text('#pragma pack(push, 1)\n#include "shared.h"\n#pragma pack(pop)\n'
                          'int call_packed() { return shared_val(); }\n')
        res = self.command(['-O2', '-include', str(hidden), '-c', str(packed),
                            '-o', str(self.work / 'packed.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn(b'distcc pch: hit', res.stderr)
        # Wrapper header using #include_next (e.g. stl_wrappers) must not become a broken
        # absolute-path PCH root that skips the real header.
        wrap_dir, real_dir = self.work / 'stl_wrap', self.work / 'stl_real'
        wrap_dir.mkdir(); real_dir.mkdir()
        (wrap_dir / 'wfun').write_text('#ifndef WRAP_WFUN\n#define WRAP_WFUN\n'
                                       '#pragma GCC system_header\n#include_next <wfun>\n#endif\n')
        (real_dir / 'wfun').write_text('#ifndef REAL_WFUN\n#define REAL_WFUN\n'
                                       'namespace wstd { inline int fn() { return 42; } }\n#endif\n')
        for i in range(4):
            ws = self.work / f'wrap{i}.cpp'
            ws.write_text(f'#include <wfun>\nint wf{i}() {{ return wstd::fn() + {i}; }}\n')
            res = self.command(['-O2', '-I', str(wrap_dir), '-I', str(real_dir), '-c', str(ws),
                                '-o', str(self.work / f'wrap{i}.o')])
            self.assertEqual(res.returncode, 0, res.stderr)
        # Unguarded #include_next wrapper (e.g. system_wrappers) included twice via an outer header
        # must NOT falsely invalidate PCH construction (Clang passes empty search_path on guarded skip).
        (wrap_dir / 'uwrap.h').write_text('#pragma GCC system_header\n#pragma GCC visibility push(default)\n'
                                          '#include_next <uwrap.h>\n#pragma GCC visibility pop\n')
        (real_dir / 'uwrap.h').write_text('#ifndef REAL_UWRAP\n#define REAL_UWRAP\n'
                                          'inline int uwrap_val() { return 11; }\n#endif\n')
        (self.work / 'outer_wrap.h').write_text('#ifndef OUTER_WRAP\n#define OUTER_WRAP\n'
                                                '#include <wfun>\n#include <uwrap.h>\n#include <uwrap.h>\n'
                                                'inline int outer_v() { return wstd::fn() + uwrap_val(); }\n#endif\n')
        for i in range(4):
            osrc = self.work / f'ow{i}.cpp'
            osrc.write_text(f'#include "outer_wrap.h"\nint owf{i}() {{ return outer_v() + {i}; }}\n')
            res = self.command(['-O2', '-DOUTER_WRAP_GROUP=1', '-I', str(wrap_dir), '-I', str(real_dir), '-c', str(osrc),
                                '-o', str(self.work / f'ow{i}.o')])
            self.assertEqual(res.returncode, 0, res.stderr)
            if i == 2:
                self.assertIn(b'distcc pch: built', res.stderr)
                self.assertIn(b'distcc pch: hit dir=', res.stderr)
            elif i == 3:
                self.assertIn(b'distcc pch: hit dir=', res.stderr)
        # Parent-directory middle tier (s_*) chains on base and hits sibling subdirs on file #1,
        # while still checking -I header shadowing.
        sub_inc = self.work / 'sub_inc'
        sub_inc.mkdir()
        (sub_inc / 'xend.h').write_text('} // close ns\n')
        (sub_inc / 'sub_base.h').write_text('#ifndef SUB_BASE_H\n#define SUB_BASE_H\n'
                                            'namespace xb { inline int sub_base_v() { return 5; }\n'
                                            '#include "xend.h"\nusing xb::sub_base_v;\n#endif\n')
        (sub_inc / 'clear_need.h').write_text('#undef NEED_TMP_MACRO\n')
        (sub_inc / 'sub_mod.h').write_text('#ifndef SUB_MOD_H\n#define SUB_MOD_H\n'
                                           '#ifdef NEED_TMP_MACRO\ninline int sub_mod_v() { return -1; }\n'
                                           '#else\ninline int sub_mod_v() { return 17; }\n#endif\n#endif\n')
        for i in range(4):
            od = self.work / 'other' / f'd{i}'
            od.mkdir(parents=True)
            osrc = od / 'f.cpp'
            osrc.write_text(f'#include "sub_base.h"\nint sb{i}() {{ return sub_base_v() + {i}; }}\n')
            res = self.command(['-O2', '-DSUB_TIER_GROUP=1', '-I', str(od), '-I', str(sub_inc),
                                '-c', str(osrc), '-o', str(od / 'f.o')])
            self.assertEqual(res.returncode, 0, res.stderr)
        for idx, name in enumerate(('a', 'b', 'c', 'd', 'e')):
            md = self.work / 'mod' / name
            md.mkdir(parents=True)
            msrc = md / 'f.cpp'
            msrc.write_text(f'#include "sub_base.h"\n#include "sub_mod.h"\n'
                            f'int sm_{name}() {{ return sub_base_v() + sub_mod_v() + {idx}; }}\n')
            res = self.command(['-O2', '-DSUB_TIER_GROUP=1', '-I', str(md), '-I', str(sub_inc),
                                '-c', str(msrc), '-o', str(md / 'f.o')])
            self.assertEqual(res.returncode, 0, res.stderr)
            if idx == 3:
                self.assertIn(b'distcc pch: built stem=s_', res.stderr)
                self.assertIn(b'distcc pch: hit sub=s_', res.stderr)
                self.assertIn(b'(chained)', res.stderr)
            elif idx == 4:
                self.assertNotIn(b'distcc pch: built', res.stderr)
                self.assertIn(b'distcc pch: hit sub=s_', res.stderr)
                self.assertIn(b'(chained)', res.stderr)
        sd = self.work / 'mod' / 'shadow'
        sd.mkdir(parents=True)
        (sd / 'sub_mod.h').write_text('#ifndef SUB_MOD_H\n#define SUB_MOD_H\n'
                                      'inline int sub_mod_v() { return 99; }\n#endif\n')
        ssrc = sd / 'f.cpp'
        ssrc.write_text('#include "sub_base.h"\n#include "sub_mod.h"\n'
                        'int main() { return (sub_base_v() + sub_mod_v()) == 104 ? 0 : 1; }\n')
        res = self.command(['-O2', '-DSUB_TIER_GROUP=1', '-I', str(sd), '-I', str(sub_inc),
                            '-c', str(ssrc), '-o', str(sd / 'f.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn(b'distcc pch: hit sub=', res.stderr)
        subprocess.check_call([clangxx, str(sd / 'f.o'), '-o', str(sd / 'f')])
        self.assertEqual(subprocess.run([str(sd / 'f')]).returncode, 0)
        # Balanced #pragma pack(push, 1)/pop and named push/pop before a PCH root must still hit.
        bp = self.work / 'mod' / 'f'
        bp.mkdir(parents=True)
        bpsrc = bp / 'f.cpp'
        bpsrc.write_text('#pragma pack(push, 1)\nstruct P1 { char c; int i; };\n#pragma pack(pop)\n'
                         '#pragma pack(push, cryptoki, 1)\nstruct P2 { char c; int i; };\n'
                         '#pragma pack(pop, cryptoki)\n'
                         '#include "sub_base.h"\n#include "sub_mod.h"\n'
                         'int main() { return (sizeof(P1) == 5 && sizeof(P2) == 5 && '
                         'sub_base_v() + sub_mod_v() == 22) ? 0 : 1; }\n')
        res = self.command(['-O2', '-DSUB_TIER_GROUP=1', '-I', str(bp), '-I', str(sub_inc),
                            '-c', str(bpsrc), '-o', str(bp / 'f.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn(b'distcc pch: hit sub=s_', res.stderr)
        subprocess.check_call([clangxx, str(bp / 'f.o'), '-o', str(bp / 'f')])
        self.assertEqual(subprocess.run([str(bp / 'f')]).returncode, 0)
        # Symlinked -I directory absent from consumer resolves to the same FileId and must hit without rebuild.
        sym_dir = self.work / 'mod_sym'
        sym_dir.mkdir()
        (sym_dir / 'sub_mod.h').symlink_to(sub_inc / 'sub_mod.h')
        (sym_dir / 'sub_base.h').symlink_to(sub_inc / 'sub_base.h')
        (sym_dir / 'xend.h').symlink_to(sub_inc / 'xend.h')
        (sym_dir / 'clear_need.h').symlink_to(sub_inc / 'clear_need.h')
        gd = self.work / 'mod' / 'g'
        gd.mkdir(parents=True)
        gsrc = gd / 'f.cpp'
        gsrc.write_text('#include "sub_base.h"\n#define NEED_TMP_MACRO 1\n#include "clear_need.h"\n'
                        '#define NEED_TMP_MACRO 1\n#include "clear_need.h"\n'
                        'namespace xuse {\n#include "sub_base.h"\n'
                        'int xv = 1;\n#include "xend.h"\n'
                        '#include "sub_mod.h"\nint sm_g() { return sub_mod_v() + xuse::xv; }\n')
        res = self.command(['-O2', '-DSUB_TIER_GROUP=1', '-I', str(sym_dir),
                            '-c', str(gsrc), '-o', str(gd / 'f.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn(b'distcc pch: built', res.stderr)
        self.assertIn(b'distcc pch: hit sub=s_', res.stderr)
        # Re-defining a previously undef'd macro must NOT be treated as an identical redefinition.
        hd = self.work / 'mod' / 'h'
        hd.mkdir(parents=True)
        hsrc = hd / 'f.cpp'
        hsrc.write_text('#include "sub_base.h"\n#define NEED_TMP_MACRO 1\n#include "clear_need.h"\n'
                        '#define NEED_TMP_MACRO 1\n#include "sub_mod.h"\n'
                        'int main() { return sub_mod_v() == -1 ? 0 : 1; }\n')
        res = self.command(['-O2', '-DSUB_TIER_GROUP=1', '-I', str(sub_inc),
                            '-c', str(hsrc), '-o', str(hd / 'f.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn(b'distcc pch: hit sub=', res.stderr)
        subprocess.check_call([clangxx, str(hd / 'f.o'), '-o', str(hd / 'f')])
        self.assertEqual(subprocess.run([str(hd / 'f')]).returncode, 0)
        # Pure alias header (typedef/using) included under different ambient visibility must still hit.
        (sub_inc / 'alias_only.h').write_text('#ifndef ALIAS_ONLY_H\n#define ALIAS_ONLY_H\n'
                                              'typedef int my_i32;\nnamespace ns { using ::my_i32; }\n#endif\n')
        for i in range(4):
            asrc = self.work / f'al{i}.cpp'
            vis = 'default' if i < 3 else 'hidden'
            asrc.write_text(f'#pragma GCC visibility push({vis})\n#include "alias_only.h"\n'
                            f'#pragma GCC visibility pop\nns::my_i32 af{i}() {{ return {i}; }}\n')
            res = self.command(['-O2', '-DALIAS_VIS_GROUP=1', '-I', str(sub_inc),
                                '-c', str(asrc), '-o', str(self.work / f'al{i}.o')])
            self.assertEqual(res.returncode, 0, res.stderr)
            if i == 3:
                self.assertIn(b'distcc pch: hit dir=', res.stderr)
        subprocess.check_call([clangxx, str(self.work / 'conflict.o'), '-o', str(self.work / 'conflict')])
        self.assertEqual(subprocess.run([str(self.work / 'conflict')]).returncode, 0)
        # TU not including shared.h must bypass PCH and keep .d free of phantom headers.
        plain = self.work / 'plain.cpp'
        plain.write_text('int solo() { return 1; }\n')
        res = self.command(['-O2', '-include', str(hidden), '-MD', '-MF', str(self.work / 'plain.d'),
                            '-c', str(plain), '-o', str(self.work / 'plain.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn(b'distcc pch: hit', res.stderr)
        self.assertNotIn('shared.h', (self.work / 'plain.d').read_text())
        # Header modification invalidates cached PCH.
        hdr.write_text('#ifndef SHARED_H\n#define SHARED_H\nstatic inline int shared_val() { return 42; }\n#endif\n')
        st = hdr.stat()
        os.utime(hdr, ns=(st.st_atime_ns, st.st_mtime_ns + 1_000_000_000))
        edited = self.work / 'edited.cpp'
        edited.write_text('#include "shared.h"\nint main() { return shared_val() == 42 ? 0 : 1; }\n')
        res = self.command(['-O2', '-include', str(hidden), '-c', str(edited),
                            '-o', str(self.work / 'edited.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        subprocess.check_call([clangxx, str(self.work / 'edited.o'), '-o', str(self.work / 'edited')])
        self.assertEqual(subprocess.run([str(self.work / 'edited')]).returncode, 0)
        # Opt-out via DISTCC_CLANG_PCH=0 produces zero PCH hits.
        self.env['DISTCC_CLANG_PCH'] = '0'
        res = self.command(['-O2', '-include', str(hidden), '-c', str(self.work / 'tu3.cpp'),
                            '-o', str(self.work / 'tu3_off.o')])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn(b'distcc pch:', res.stderr)

    def test_external_linker_exec_does_not_race_setpgid(self):
        from concurrent.futures import ThreadPoolExecutor
        self.start_local()
        lld = shutil.which('ld.lld')
        if not lld:
            self.skipTest('ld.lld required')
        src = self.work / 'link_race.c'
        obj = self.work / 'link_race.o'
        src.write_text('int main(void) { return 0; }\n')
        res = self.command(['-c', str(src), '-o', str(obj)])
        self.assertEqual(res.returncode, 0, res.stderr)
        wrapper_dir = self.work / 'custom-ld'
        wrapper_dir.mkdir()
        wrapper = wrapper_dir / 'ld.lld'
        wrapper.write_text(f'#!/bin/sh\nexec "{lld}" "$@"\n')
        wrapper.chmod(0o755)

        def link_one(i):
            out = self.work / f'link_race_{i}'
            return self.command(['-fuse-ld=lld', '-B', str(wrapper_dir), str(obj), '-o', str(out)])

        with ThreadPoolExecutor(max_workers=8) as pool:
            results = list(pool.map(link_one, range(24)))
        for i, r in enumerate(results):
            self.assertEqual(r.returncode, 0, f'link {i} failed ({r.returncode}): {r.stderr}')
            self.assertEqual(subprocess.run([str(self.work / f'link_race_{i}')]).returncode, 0)

    def test_driver_werror_and_suppression_mappings_and_randstruct(self):
        self.start_local()
        # 1. Driver-level -Werror=ignored-optimization-argument must match direct clang.
        direct = subprocess.run(
            [self.compiler, '-Werror=ignored-optimization-argument', '-falign-jumps=1',
             '-c', '-x', 'c', '/dev/null', '-o', '/dev/null'],
            capture_output=True, timeout=30)
        via_distcc = self.command(
            ['-Werror=ignored-optimization-argument', '-falign-jumps=1',
             '-c', '-x', 'c', '/dev/null', '-o', '/dev/null'])
        self.assertEqual(via_distcc.returncode, direct.returncode, via_distcc.stderr)

        # 2. --warning-suppression-mappings= and -frandomize-layout-seed-file= must work without crashing.
        supp = self.work / 'suppress.txt'
        supp.write_text('[unused-variable]\nsrc:*\n')
        seed = self.work / 'randstruct.seed'
        seed.write_text('0514dd7d64a1f2e95b81d6f1ed947d99f5c796b03029781a91b435553a326bd7\n')
        src = self.work / 'kflags.c'
        src.write_text('struct __attribute__((randomize_layout)) s { int a; int b; };\n'
                       'int f(struct s *p) { int unused = 0; return p->a + p->b; }\n')
        obj = self.work / 'kflags.o'
        res = self.command(
            ['-Wall', '-Werror', f'--warning-suppression-mappings={supp}',
             f'-frandomize-layout-seed-file={seed}', '-c', str(src), '-o', str(obj)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertTrue(obj.exists())

    def test_resident_worker_releases_working_directory(self):
        self.start_local(hosts=self.host(0, ',tcp'))
        subdir = self.work / 'ephemeral'
        subdir.mkdir()
        src = subdir / 'unit.c'
        obj = subdir / 'unit.o'
        src.write_text('int f(void) { return 7; }\n')
        res = subprocess.run([self.build / 'distcc', self.compiler, '-c', 'unit.c', '-o', 'unit.o'],
                             cwd=subdir, env=self.env, capture_output=True, text=True, timeout=30)
        self.assertEqual(res.returncode, 0, res.stderr)
        log = (self.work / 'client.log').read_text()
        match = re.search(r'started local compiler libraries pid=(\d+)', log)
        self.assertIsNotNone(match, log)
        pid = match.group(1)
        self.assertEqual(os.readlink(f'/proc/{pid}/cwd'), '/')
        shutil.rmtree(subdir)
        src2 = self.work / 'after.c'
        obj2 = self.work / 'after.o'
        src2.write_text('int g(void) { return 9; }\n')
        res2 = self.command(['-c', str(src2), '-o', str(obj2)])
        self.assertEqual(res2.returncode, 0, res2.stderr)
        self.assertEqual(os.readlink(f'/proc/{pid}/cwd'), '/')


if __name__ == '__main__':
    unittest.main()
