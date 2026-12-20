# SPDX-License-Identifier: LGPL-2.1
"""
The configuration file (src/options.c): a JSON object whose members are
the long options, without their dashes, read from the built-in path or
from --config FILE (-C).

The command line overrides the file. Every value goes through the
command line's own checks, and the checks across options run on what the
two give together. A key that is not a setting, a value of the wrong
type, and a file others can write are refused before anything is done.
With --mock the built-in file is not read, unless --config names one.

tests/discovery-tests.c covers what a JSON value is turned into
(test_opts_from_json) and the built-in file with --mock
(test_opts_mock_skips_default), which a test here cannot plant.
"""

import json
import os
import re
import shutil
import stat
import subprocess
import tempfile

import pytest

from conftest import PROJECT_ROOT, _find_free_port, _wait_for_service

MOCK = str(PROJECT_ROOT / "mock" / "single-sld.json")

# the options of --help that are not settings of the file
COMMAND_LINE_ONLY = {"mock", "check", "config", "help", "version"}

# one value each setting takes
VALID = {
    "port": 8080,
    "threads": 4,
    "rescan": 30,
    "mctp": True,
    "ioctl": True,
    "event-poll": 10,
    "allow-mctp-restricted": True,
    "lock-file": None,		# a path in tmp_path
    "state-dir": None,		# a path in tmp_path
    "pbr-manage": True,
    "fm-pid": "0x010",
    "pbr-pids": "0x001-0x00f",
    "no-pbr": True,
    "pbr-isl-latency-ns": 100,
    "verbose": True,
}

OPTION = r"^\s+(?:-(\w), )?--([\w-]+)"


@pytest.fixture(autouse=True)
def _in_tmp_path(tmp_path, monkeypatch):
    """A relative path taken by mistake lands in the test's directory, not
    in the source tree"""
    monkeypatch.chdir(tmp_path)


def run(executable, *args, env=None):
    return subprocess.run([str(executable), *args], capture_output=True,
                          text=True, timeout=30, env=env)


def write(path, settings, mode=0o644):
    """@settings, a dict, as JSON, or a str as it is, in @path"""
    path.write_text(settings if isinstance(settings, str)
                    else json.dumps(settings))
    os.chmod(path, mode)
    return path


def check(executable, conf, *args):
    """--check of the mock topology with the configuration file @conf"""
    return run(executable, "-M", MOCK, "-c", "-C", str(conf), *args)


def serve(executable, *args, port=None):
    """A daemon serving the mock topology until it is stopped: its log.
    No -p unless @port is given, so a file's port is used."""
    port = port or _find_free_port()
    with tempfile.TemporaryFile() as log:
        proc = subprocess.Popen([str(executable), "-M", MOCK, "-e", "0",
                                 "-r", "0", *args],
                                stdout=log, stderr=subprocess.STDOUT)
        up = _wait_for_service(f"http://localhost:{port}/redfish/v1",
                               timeout=10)
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        log.seek(0)
        text = log.read().decode()
    return up, text


def hardware_env(tmp_path):
    """Lock and state directories of the test's own, for a run without --mock."""
    return dict(os.environ, RUNTIME_DIRECTORY=str(tmp_path / "run"),
                STATE_DIRECTORY=str(tmp_path / "state"))


def settings_of_help(executable):
    usage = run(executable, "--help").stdout
    return {long for _, long in re.findall(OPTION, usage, re.M)} - \
        COMMAND_LINE_ONLY


def valid(key, tmp_path):
    value = VALID[key]
    if value is None:
        value = str(tmp_path / key)
    return value


def test_the_port_of_the_file_is_served(cxl_fmd_executable, tmp_path):
    port = _find_free_port()
    conf = write(tmp_path / "c.conf", {"port": port})
    up, log = serve(cxl_fmd_executable, "-C", str(conf), port=port)
    assert up, log


def test_the_command_line_overrides_the_file(cxl_fmd_executable, tmp_path):
    port = _find_free_port()
    conf = write(tmp_path / "c.conf", {"port": _find_free_port()})
    up, log = serve(cxl_fmd_executable, "-C", str(conf), "-p", str(port),
                    port=port)
    assert up, log
    # and in either order
    port = _find_free_port()
    up, log = serve(cxl_fmd_executable, "-p", str(port), "-C", str(conf),
                    port=port)
    assert up, log


@pytest.mark.parametrize("key", sorted(VALID))
def test_every_setting_is_taken(cxl_fmd_executable, tmp_path, key):
    conf = write(tmp_path / "c.conf", {key: valid(key, tmp_path)})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 0, proc
    assert f"{conf}: valid" in proc.stdout, proc.stdout


def test_all_settings_together(cxl_fmd_executable, tmp_path):
    conf = write(tmp_path / "c.conf",
                 {key: valid(key, tmp_path) for key in VALID
                  if key not in ("no-pbr",)})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 0, proc


def test_an_unknown_key_is_refused(cxl_fmd_executable, tmp_path):
    conf = write(tmp_path / "c.conf", {"prot": 8080})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert f'cxl-fmd: {conf}: "prot" is not a setting' in proc.stderr, \
        proc.stderr
    assert "valid" not in proc.stdout, proc.stdout


@pytest.mark.parametrize("key", sorted(COMMAND_LINE_ONLY))
def test_a_command_line_option_is_not_a_setting(cxl_fmd_executable, tmp_path,
                                                key):
    conf = write(tmp_path / "c.conf", {key: MOCK if key in ("mock", "config")
                                       else True})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert (f'{conf}: "{key}" is not a setting: it is a command-line '
            "option only") in proc.stderr, proc.stderr


@pytest.mark.parametrize("key, value, expected", [
    ("port", "x", "Invalid port: x"),
    ("port", 8080.0, "a number is expected"),
    ("port", None, "a number is expected"),
    ("port", [8080], "a number is expected"),
    ("port", True, "a number is expected"),
    ("pbr-manage", "yes", "true or false is expected"),
    ("pbr-manage", 1, "true or false is expected"),
    ("pbr-manage", None, "true or false is expected"),
    ("state-dir", 5, "a string is expected"),
    ("lock-file", {"path": "/x"}, "a string is expected"),
    ("pbr-pids", 5, "a string is expected"),
], ids=lambda v: json.dumps(v))
def test_a_value_of_the_wrong_type_is_refused(cxl_fmd_executable, tmp_path,
                                              key, value, expected):
    conf = write(tmp_path / "c.conf", {key: value})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert f'cxl-fmd: {conf}: "{key}": {expected}' in proc.stderr, \
        proc.stderr


@pytest.mark.parametrize("key, value, option, arg", [
    ("port", 0, "-p", "0"),
    ("port", 70000, "-p", "70000"),
    ("threads", 0, "-N", "0"),
    ("rescan", 86401, "-r", "86401"),
    ("event-poll", -1, "-e", "-1"),
    ("event-poll", 86401, "-e", "86401"),
    # 2^32: not taken as 0, which would turn the polling off
    ("event-poll", 4294967296, "-e", "4294967296"),
    # beyond a long: a string, as JSON refuses such an integer itself
    ("event-poll", "99999999999999999999", "-e", "99999999999999999999"),
    ("fm-pid", "0xfff", "--fm-pid", "0xfff"),
    ("fm-pid", 4095, "--fm-pid", "4095"),
    ("pbr-pids", "0x10-0x01", "--pbr-pids", "0x10-0x01"),
    ("pbr-isl-latency-ns", 0, "--pbr-isl-latency-ns", "0"),
    ("lock-file", "", "--lock-file", ""),
    ("state-dir", "", "--state-dir", ""),
])
def test_a_value_out_of_range_is_refused_as_on_the_command_line(
        cxl_fmd_executable, tmp_path, key, value, option, arg):
    """The same check, and the same words, as the command line's"""
    cli = run(cxl_fmd_executable, "-M", MOCK, "-c", option, arg)
    assert cli.returncode == 1, cli
    message = cli.stderr.splitlines()[0]
    conf = write(tmp_path / "c.conf", {key: value})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert f'cxl-fmd: {conf}: "{key}": {message}' in proc.stderr, \
        (message, proc.stderr)


@pytest.mark.parametrize("value", ["0", "86400"])
def test_the_ends_of_the_event_poll_range_are_taken(cxl_fmd_executable,
                                                     tmp_path, value):
    """--event-poll takes 0 to 86400, as --rescan does"""
    proc = run(cxl_fmd_executable, "-M", MOCK, "-c", "-e", value)
    assert proc.returncode == 0, proc
    conf = write(tmp_path / "c.conf", {"event-poll": int(value)})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 0, proc


@pytest.mark.parametrize("value", ["86401", "4294967296",
                                   "99999999999999999999"])
def test_an_event_poll_out_of_range_is_named(cxl_fmd_executable, value):
    proc = run(cxl_fmd_executable, "-M", MOCK, "-c", "-e", value)
    assert proc.returncode == 1, proc
    assert proc.stderr.startswith(
        f"Invalid event poll interval: {value}\n"), proc.stderr


def test_a_syntax_error_is_placed(cxl_fmd_executable, tmp_path):
    conf = write(tmp_path / "c.conf", '{\n  "port": 8080,\n  "rescan" 5\n}\n')
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert re.search(rf"cxl-fmd: {re.escape(str(conf))}:3:\d+: ",
                     proc.stderr), proc.stderr


def test_a_duplicate_key_is_refused(cxl_fmd_executable, tmp_path):
    conf = write(tmp_path / "c.conf", '{"port": 8080, "port": 8081}')
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert re.search(rf"{re.escape(str(conf))}:\d+:\d+: duplicate object key",
                     proc.stderr), proc.stderr


@pytest.mark.parametrize("text", ['[{"port": 8080}]', '8080', '"port"',
                                  'null'])
def test_the_top_level_is_an_object(cxl_fmd_executable, tmp_path, text):
    conf = write(tmp_path / "c.conf", text)
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert f"{conf}: the configuration is a JSON object of settings" in \
        proc.stderr, proc.stderr


def test_an_empty_object_is_no_setting(cxl_fmd_executable, tmp_path):
    conf = write(tmp_path / "c.conf", "{}")
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 0, proc


def test_the_settings_are_the_options(cxl_fmd_executable):
    """Each long option of --help is a setting of the file, or one of the
    few that are of the command line only: an option added to one and not
    the other fails here."""
    usage = run(cxl_fmd_executable, "--help").stdout
    assert re.search(r"^\s+-C, --config FILE", usage, re.M), usage
    assert settings_of_help(cxl_fmd_executable) == set(VALID)


def test_the_last_config_given_is_the_one_read(cxl_fmd_executable, tmp_path):
    bad = write(tmp_path / "bad.conf", {"prot": 8080})
    good = write(tmp_path / "good.conf", {"port": 8080})
    proc = run(cxl_fmd_executable, "-M", MOCK, "-c", "-C", str(bad),
               "-C", str(good))
    assert proc.returncode == 0, proc
    assert proc.stdout.splitlines()[0] == f"{good}: valid", proc.stdout
    proc = run(cxl_fmd_executable, "-M", MOCK, "-c", "-C", str(good),
               "--config", str(bad))
    assert proc.returncode == 1, proc
    assert str(good) not in proc.stdout + proc.stderr, proc


def test_a_config_file_given_must_be_there(cxl_fmd_executable, tmp_path):
    conf = tmp_path / "none.conf"
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert (f"cxl-fmd: cannot open the configuration file {conf}: "
            "No such file or directory") in proc.stderr, proc.stderr


def test_the_default_file_need_not_be_there(cxl_fmd_executable, tmp_path):
    usage = run(cxl_fmd_executable, "--help").stdout
    m = re.search(r"--config FILE.*?\(default:\s+([^;\s)]+)", usage, re.S)
    assert m, usage
    if os.path.exists(m.group(1)):
        pytest.skip(f"{m.group(1)} is there on this host")
    (tmp_path / "run").mkdir()
    proc = run(cxl_fmd_executable, "-i", "-c", env=hardware_env(tmp_path))
    assert "configuration" not in proc.stderr, proc.stderr
    assert "Discovering" in proc.stderr, proc.stderr


@pytest.mark.parametrize("mode", [0o666, 0o662, 0o620, 0o664, 0o646])
def test_a_file_others_can_write_is_refused(cxl_fmd_executable, tmp_path,
                                            mode):
    """It names the lock file, which is truncated as cxl-fmd's user"""
    conf = write(tmp_path / "c.conf", {"port": 8080}, mode)
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert f"cxl-fmd: {conf}: refused: writable by group or others" in \
        proc.stderr, proc.stderr


@pytest.mark.parametrize("mode", [0o644, 0o600, 0o400, 0o444, 0o640])
def test_a_file_only_its_owner_can_write_is_taken(cxl_fmd_executable,
                                                  tmp_path, mode):
    conf = write(tmp_path / "c.conf", {"port": 8080}, mode)
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 0, proc


def test_a_link_is_followed(cxl_fmd_executable, tmp_path):
    """As a Kubernetes ConfigMap is mounted: the file it names is checked"""
    conf = write(tmp_path / "c.conf", {"port": 8080})
    link = tmp_path / "link.conf"
    link.symlink_to(conf)
    proc = check(cxl_fmd_executable, link)
    assert proc.returncode == 0, proc
    os.chmod(conf, 0o666)
    proc = check(cxl_fmd_executable, link)
    assert proc.returncode == 1, proc
    assert "writable by group or others" in proc.stderr, proc.stderr


def test_a_file_of_another_user_is_refused(cxl_fmd_executable, tmp_path):
    """Neither root's nor that of the user cxl-fmd runs as"""
    if os.geteuid() != 0:
        pytest.skip("needs root, to give the file to another user")
    conf = write(tmp_path / "c.conf", {"port": 8080})
    os.chown(conf, 65534, -1)
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert (f"{conf}: owned by uid 65534, not by root or the user cxl-fmd "
            "runs as") in proc.stderr, proc.stderr


def test_a_file_of_another_user_is_refused_unprivileged(cxl_fmd_executable):
    """The same, without root: in a user namespace of its own (unshare -r)
    cxl-fmd runs as root, and a file of root's, or of any user but the
    test's, whose uid is not mapped there, shows as the overflow uid. Its
    owner is checked before its contents are read."""
    if os.geteuid() == 0:
        pytest.skip("as root, root's files are root's in the namespace too")
    unshare = shutil.which("unshare")
    if not unshare or subprocess.run([unshare, "-r", "true"],
                                     capture_output=True).returncode != 0:
        pytest.skip("no user namespace for an unprivileged user")
    conf = "/etc/passwd"
    st = os.stat(conf)
    if (st.st_uid == os.geteuid() or not stat.S_ISREG(st.st_mode)
            or st.st_mode & (stat.S_IWGRP | stat.S_IWOTH)):
        pytest.skip(f"{conf} is not a file of another user's that only "
                    "its owner can write")
    with open("/proc/sys/kernel/overflowuid") as f:
        overflow = int(f.read())
    proc = subprocess.run([unshare, "-r", str(cxl_fmd_executable), "-M",
                           MOCK, "-c", "-C", conf], capture_output=True,
                          text=True, timeout=30)
    assert proc.returncode == 1, proc
    assert (f"{conf}: owned by uid {overflow}, not by root or the user "
            "cxl-fmd runs as") in proc.stderr, proc.stderr


def test_an_unknown_option_is_reported_once(cxl_fmd_executable, tmp_path):
    """The first pass, which only looks for --config, says nothing"""
    proc = run(cxl_fmd_executable, "-M", MOCK, "-c", "--bogus")
    assert proc.returncode == 1, proc
    assert proc.stderr.count("unrecognized option") == 1, proc.stderr
    proc = run(cxl_fmd_executable, "-M", MOCK, "-c", "-Z")
    assert proc.returncode == 1, proc
    assert proc.stderr.count("invalid option") == 1, proc.stderr


@pytest.mark.parametrize("args", [["foo"], ["foo", "-c"], ["--", "extra"],
                                  ["-C", "CONF", "--", "extra"]])
def test_an_argument_that_is_no_option_is_refused(cxl_fmd_executable,
                                                  tmp_path, args):
    """cxl-fmd takes no operand: one left over is an error, not ignored"""
    conf = write(tmp_path / "c.conf", {"port": 8080})
    args = [str(conf) if a == "CONF" else a for a in args]
    proc = run(cxl_fmd_executable, "-M", MOCK, "-c", *args)
    assert proc.returncode == 1, proc
    stray = args[-1] if args[-1] != "-c" else args[0]
    assert f"cxl-fmd: unexpected argument: {stray}\n" in proc.stderr, \
        proc.stderr
    assert proc.stdout.startswith("Usage: "), proc.stdout
    assert "Discovered" not in proc.stdout + proc.stderr, proc


@pytest.mark.parametrize("what", ["directory", "fifo", "dev-null"])
def test_a_file_that_is_not_regular_is_refused(cxl_fmd_executable, tmp_path,
                                               what):
    if what == "directory":
        conf = tmp_path / "c.conf"
        conf.mkdir()
        os.chmod(conf, 0o755)
    elif what == "fifo":
        conf = tmp_path / "c.conf"
        os.mkfifo(conf, 0o644)
    else:
        conf = "/dev/null"
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert f"cxl-fmd: {conf}: not a regular file" in proc.stderr, proc.stderr


@pytest.mark.parametrize("conf, args, expected", [
    ({"ioctl": True}, ("-m",), "MCTP"),
    ({"mctp": True}, ("-i",), "ioctl"),
    ({"ioctl": True}, (), "ioctl"),
    ({"mctp": True, "ioctl": True}, (), "MCTP and ioctl"),
    ({"ioctl": True}, ("-m", "-i"), "MCTP and ioctl"),
    ({"mctp": False}, (), "MCTP"),
    ({}, (), "MCTP"),
])
def test_the_command_line_transports_replace_the_files(cxl_fmd_executable,
                                                       tmp_path, conf, args,
                                                       expected):
    path = write(tmp_path / "c.conf", conf)
    proc = check(cxl_fmd_executable, path, "-v", *args)
    assert proc.returncode == 0, proc
    assert f"Transports: {expected}\n" in proc.stderr, proc.stderr


def test_the_checks_across_options_take_both(cxl_fmd_executable, tmp_path):
    conf = write(tmp_path / "c.conf", {"no-pbr": True})
    proc = check(cxl_fmd_executable, conf, "--pbr-manage")
    assert proc.returncode == 1, proc
    assert (f"--pbr-manage and --no-pbr cannot both be given "
            f"(configuration: {conf})") in proc.stderr, proc.stderr

    conf = write(tmp_path / "c.conf", {"pbr-pids": "0x10-0x30"})
    proc = check(cxl_fmd_executable, conf, "--fm-pid", "0x20")
    assert proc.returncode == 1, proc
    assert (f"--pbr-pids 0x10-0x30 holds the FM PID 0x020 "
            f"(configuration: {conf})") in proc.stderr, proc.stderr


def test_pbr_manage_of_the_file_needs_an_fm_pid(cxl_fmd_executable, tmp_path):
    """On hardware: refused before a lock is taken or a state directory
    made"""
    (tmp_path / "run").mkdir()
    conf = write(tmp_path / "c.conf", {"pbr-manage": True})
    proc = run(cxl_fmd_executable, "-i", "-p", str(_find_free_port()),
               "-C", str(conf), env=hardware_env(tmp_path))
    assert proc.returncode == 1, proc
    assert (f"--pbr-manage needs --fm-pid PID (configuration: {conf})"
            in proc.stderr), proc.stderr
    assert "Discovering" not in proc.stderr + proc.stdout, proc.stderr
    assert list((tmp_path / "run").iterdir()) == []
    assert not (tmp_path / "state").exists()


def test_the_messages_of_the_command_line_alone_are_unchanged(
        cxl_fmd_executable):
    proc = run(cxl_fmd_executable, "-M", MOCK, "-c", "--no-pbr",
               "--pbr-manage")
    assert proc.returncode == 1, proc
    assert proc.stderr == ("cxl-fmd: --pbr-manage and --no-pbr cannot both "
                           "be given\n"), proc.stderr


def test_pbr_manage_of_the_file_is_taken(cxl_fmd_executable, tmp_path):
    conf = write(tmp_path / "c.conf", {"pbr-manage": True, "verbose": True,
                                       "state-dir": str(tmp_path / "state")})
    port = _find_free_port()
    up, log = serve(cxl_fmd_executable, "-C", str(conf), "-p", str(port),
                    port=port)
    assert up, log
    assert "PBR switches: managed (--pbr-manage)" in log, log
    assert f"configuration read from {conf}" in log, log

    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 0, proc
    assert "--pbr-manage is ignored with --check" in proc.stderr, proc.stderr


def test_the_paths_of_the_file_are_used(cxl_fmd_executable, tmp_path):
    lock = tmp_path / "fmd.lock"
    state = tmp_path / "state"
    conf = write(tmp_path / "c.conf", {"lock-file": str(lock),
                                       "state-dir": str(state)})
    port = _find_free_port()
    up, log = serve(cxl_fmd_executable, "-C", str(conf), "-p", str(port),
                    port=port)
    assert up, log
    assert f"holding the lock file {lock}" in log, log
    assert lock.exists(), log
    assert state.is_dir() and list(state.iterdir()), log


@pytest.mark.parametrize("key", ["lock-file", "state-dir"])
@pytest.mark.parametrize("path", ["fmd.lock", "./state", "../x", "~/x"])
def test_a_relative_path_is_refused(cxl_fmd_executable, tmp_path, key, path):
    """Relative to what? A service's working directory is /"""
    conf = write(tmp_path / "c.conf", {key: path})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert f'{conf}: "{key}": an absolute path is expected' in proc.stderr, \
        proc.stderr


@pytest.mark.parametrize("option", ["--help", "-h", "--version", "-V"])
def test_help_does_not_read_the_file(cxl_fmd_executable, tmp_path, option):
    conf = write(tmp_path / "c.conf", "{ broken", 0o666)
    for args in (("-C", str(conf), option), (option, "-C", str(conf))):
        proc = run(cxl_fmd_executable, *args)
        assert proc.returncode == 0, proc
        assert "configuration" not in proc.stderr, proc.stderr


def test_check_reports_the_file(cxl_fmd_executable, tmp_path):
    conf = write(tmp_path / "c.conf", {"port": 8080})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 0, proc
    assert proc.stdout.splitlines()[0] == f"{conf}: valid", proc.stdout
    assert f"{MOCK}: valid" in proc.stdout, proc.stdout

    # a file in error stops it before anything is done
    conf = write(tmp_path / "c.conf", {"port": 0})
    proc = check(cxl_fmd_executable, conf)
    assert proc.returncode == 1, proc
    assert "valid" not in proc.stdout, proc.stdout
    assert "starting" not in proc.stderr, proc.stderr
    assert "MOCK" not in proc.stderr, proc.stderr

    # without --mock, nothing is discovered
    proc = run(cxl_fmd_executable, "-i", "-c", "-C", str(conf),
               env=hardware_env(tmp_path))
    assert proc.returncode == 1, proc
    assert "Discovering" not in proc.stderr, proc.stderr
    assert not (tmp_path / "run").exists()


def test_every_setting_of_the_file_is_checked(cxl_fmd_executable, tmp_path):
    """Even one the command line overrides, so --check finds it"""
    conf = write(tmp_path / "c.conf", {"port": 0})
    proc = check(cxl_fmd_executable, conf, "-p", "8080")
    assert proc.returncode == 1, proc
    assert f'{conf}: "port": Invalid port: 0' in proc.stderr, proc.stderr


def test_a_flag_of_the_file_is_not_dropped_by_the_command_line(
        cxl_fmd_executable, tmp_path):
    """A flag set in either is set: the command line only adds"""
    conf = write(tmp_path / "c.conf", {"no-pbr": True})
    proc = check(cxl_fmd_executable, conf, "-v")
    assert proc.returncode == 0, proc
    assert "PBR switches: not looked for (--no-pbr)" in proc.stderr, \
        proc.stderr


EXAMPLE = PROJECT_ROOT / "docs" / "cxl-fmd.conf.example"


def test_the_example_names_every_setting(cxl_fmd_executable):
    settings = json.loads(EXAMPLE.read_text())
    assert set(settings) == settings_of_help(cxl_fmd_executable)


def test_the_example_is_valid(cxl_fmd_executable, tmp_path):
    """As it is installed, with the paths of the command line over its
    own: the file's are the defaults, which a test cannot use"""
    conf = tmp_path / "cxl-fmd.conf"
    shutil.copy(EXAMPLE, conf)
    os.chmod(conf, 0o644)
    proc = check(cxl_fmd_executable, conf, "--lock-file",
                 str(tmp_path / "fmd.lock"), "--state-dir",
                 str(tmp_path / "state"))
    assert proc.returncode == 0, proc
    assert f"{conf}: valid" in proc.stdout, proc.stdout
    assert (tmp_path / "fmd.lock").exists()
