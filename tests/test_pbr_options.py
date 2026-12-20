# SPDX-License-Identifier: LGPL-2.1
"""
The options for a PBR fabric (src/main.c) and the FM UUID (src/pbr.c).

cxl-fmd writes to a PBR switch only with --pbr-manage: registering as its
primary FM cannot be undone (CXL r4.0 Table 8-304 Claim Ownership has
Operations 00h-03h, and none gives a registration up). To register it
needs a PID of its own, --fm-pid, which is 12 bits and not FFFh
("Attempting to register or assign a PID of FFFh shall result in an Invalid
Input failure return code", Section 8.2.10.8.2), and a UUID, which it draws
once and keeps in fm-uuid of the state directory. --pbr-pids names the PIDs
it may assign, --no-pbr has it send no PBR command at all, and --check
changes nothing, so it manages nothing.

tests/discovery-tests.c covers the file itself (test_fm_identity).
"""

import os
import re
import stat
import subprocess
import tempfile

import pytest

from conftest import PROJECT_ROOT, _find_free_port, _wait_for_service

MOCK = str(PROJECT_ROOT / "mock" / "single-sld.json")

# RFC 4122 Section 4.4: version 4, variant 10b
UUID_V4 = r"[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}"

KNOWN = "00112233-4455-6677-8899-aabbccddeeff"


def run(executable, *args, env=None):
    return subprocess.run([str(executable), *args], capture_output=True,
                          text=True, timeout=30, env=env)


def no_config(tmp_path):
    """An empty configuration file: a run without --mock reads the
    default one, and the host's settings are kept out of the test"""
    conf = tmp_path / "empty.conf"
    if not conf.exists():
        conf.write_text("{}")
        os.chmod(conf, 0o644)
    return str(conf)


def check(executable, *args):
    """--check of a mock topology: the options are read, nothing is served."""
    return run(executable, "-M", MOCK, "-c", *args)


def serve(executable, *args):
    """A daemon serving the mock topology until it is stopped; its log."""
    port = _find_free_port()
    with tempfile.TemporaryFile() as log:
        proc = subprocess.Popen([str(executable), "-M", MOCK, "-p", str(port),
                                 "-e", "0", "-r", "0", *args],
                                stdout=log, stderr=subprocess.STDOUT)
        up = _wait_for_service(f"http://localhost:{port}/redfish/v1")
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        log.seek(0)
        text = log.read().decode()
    assert up, "daemon did not start: " + text
    return text


def hardware_env(tmp_path):
    """Lock and state directories of the test's own, for a run without --mock."""
    return dict(os.environ, RUNTIME_DIRECTORY=str(tmp_path / "run"),
                STATE_DIRECTORY=str(tmp_path / "state"))


def test_options_are_in_the_usage(cxl_fmd_executable):
    usage = run(cxl_fmd_executable, "--help").stdout
    for option in ("--pbr-manage", "--fm-pid PID", "--pbr-pids FIRST-LAST",
                   "--no-pbr"):
        assert option in usage, usage


def test_pbr_manage_needs_an_fm_pid_on_hardware(cxl_fmd_executable, tmp_path):
    """Refused before anything is done: no lock is taken, no state directory
    is made, nothing is discovered."""
    (tmp_path / "run").mkdir()
    proc = run(cxl_fmd_executable, "-i", "--pbr-manage", "-p",
               str(_find_free_port()), "-C", no_config(tmp_path),
               env=hardware_env(tmp_path))
    assert proc.returncode == 1, proc
    assert "--pbr-manage needs --fm-pid PID" in proc.stderr, proc.stderr
    assert "Discovering" not in proc.stderr + proc.stdout, proc.stderr
    assert list((tmp_path / "run").iterdir()) == []
    assert not (tmp_path / "state").exists()


def test_pbr_manage_needs_no_fm_pid_with_a_mock(cxl_fmd_executable, tmp_path):
    """A mock topology says what the FM is itself."""
    log = serve(cxl_fmd_executable, "--pbr-manage")
    assert "needs --fm-pid" not in log, log


@pytest.mark.parametrize("pid", ["0xfff", "0xFFF", "4095", "4096", "0x1000",
                                 "-1", "", "abc", "0x", "020h", "1 ", " 1",
                                 "1,2", "0x1g", "+1", "99999999999999999999"])
def test_an_fm_pid_that_is_none_is_refused(cxl_fmd_executable, pid):
    proc = check(cxl_fmd_executable, "--fm-pid", pid)
    assert proc.returncode == 1, proc
    assert f"Invalid FM PID: {pid}" in proc.stderr, proc.stderr
    assert "valid" not in proc.stdout, proc.stdout


def test_fff_is_said_to_be_reserved(cxl_fmd_executable):
    proc = check(cxl_fmd_executable, "--fm-pid", "0xfff")
    assert "0x000 to 0xffe" in proc.stderr and "reserved" in proc.stderr, \
        proc.stderr


@pytest.mark.parametrize("pid", ["0", "0x000", "1", "0x001", "0x20", "0X20",
                                 "32", "4094", "0xffe", "0xFFE"])
def test_an_fm_pid_is_taken(cxl_fmd_executable, pid):
    proc = check(cxl_fmd_executable, "--fm-pid", pid)
    assert proc.returncode == 0, proc


@pytest.mark.parametrize("pids", ["", "5", "5-", "-5", "-", "9-5", "0x10-0xfff",
                                  "0xfff-0xfff", "1-2-3", "a-b", "1 - 2",
                                  "1..2", "0x10-4096", "-1-5"])
def test_a_pid_range_that_is_none_is_refused(cxl_fmd_executable, pids):
    proc = check(cxl_fmd_executable, "--pbr-pids", pids)
    assert proc.returncode == 1, proc
    assert f"Invalid PID range: {pids}" in proc.stderr, proc.stderr


@pytest.mark.parametrize("pids", ["0-0", "5-5", "0x000-0xffe", "1-4094",
                                  "0x100-0x1ff", "16-0x20"])
def test_a_pid_range_is_taken(cxl_fmd_executable, pids):
    proc = check(cxl_fmd_executable, "--pbr-pids", pids)
    assert proc.returncode == 0, proc


@pytest.mark.parametrize("pids", ["0x10-0x30", "0x20-0x30", "0x10-0x20",
                                  "0x20-0x20", "0-4094"])
def test_the_pid_range_cannot_hold_the_fm_pid(cxl_fmd_executable, pids):
    """In either order of the two options."""
    for args in (("--fm-pid", "0x20", "--pbr-pids", pids),
                 ("--pbr-pids", pids, "--fm-pid", "0x20")):
        proc = check(cxl_fmd_executable, *args)
        assert proc.returncode == 1, proc
        assert f"--pbr-pids {pids} holds the FM PID 0x020" in proc.stderr, \
            proc.stderr


@pytest.mark.parametrize("pids", ["0x10-0x1f", "0x21-0x30", "0-0x1f",
                                  "0x21-0xffe"])
def test_a_pid_range_beside_the_fm_pid_is_taken(cxl_fmd_executable, pids):
    proc = check(cxl_fmd_executable, "--fm-pid", "0x20", "--pbr-pids", pids)
    assert proc.returncode == 0, proc


def test_the_default_range_takes_any_fm_pid(cxl_fmd_executable):
    """Without --pbr-pids the range is 0x001-0xffe less the FM PID: it is
    only a range that was given that cannot hold it."""
    proc = check(cxl_fmd_executable, "--fm-pid", "0x001")
    assert proc.returncode == 0, proc


def test_pbr_manage_and_no_pbr_are_refused_together(cxl_fmd_executable):
    for args in (("--pbr-manage", "--no-pbr"), ("--no-pbr", "--pbr-manage")):
        proc = check(cxl_fmd_executable, *args)
        assert proc.returncode == 1, proc
        assert "--pbr-manage and --no-pbr" in proc.stderr, proc.stderr


def test_no_pbr_is_taken(cxl_fmd_executable):
    proc = check(cxl_fmd_executable, "-v", "--no-pbr")
    assert proc.returncode == 0, proc
    assert "PBR switches: not looked for (--no-pbr)" in proc.stderr, proc.stderr


def test_check_manages_nothing(cxl_fmd_executable, tmp_path):
    """--check changes nothing: --pbr-manage is ignored, with a warning, and
    no FM UUID is drawn."""
    state = tmp_path / "state"
    proc = check(cxl_fmd_executable, "-v", "--pbr-manage", "--state-dir",
                 str(state))
    assert proc.returncode == 0, proc
    assert "--pbr-manage is ignored with --check" in proc.stderr, proc.stderr
    # the option is off, not only without a state directory to manage with
    assert "PBR switches: only observed" in proc.stderr, proc.stderr
    assert "PBR switches: managed" not in proc.stderr, proc.stderr
    assert not state.exists()

    # nor is one drawn in a state directory that is there
    state.mkdir()
    proc = check(cxl_fmd_executable, "--pbr-manage", "--state-dir", str(state))
    assert proc.returncode == 0, proc
    assert list(state.iterdir()) == []


def test_check_on_hardware_asks_for_no_fm_pid(cxl_fmd_executable, tmp_path):
    (tmp_path / "run").mkdir()
    proc = run(cxl_fmd_executable, "-i", "-c", "--pbr-manage",
               "-C", no_config(tmp_path), env=hardware_env(tmp_path))
    assert "needs --fm-pid" not in proc.stderr, proc.stderr
    assert "--pbr-manage is ignored with --check" in proc.stderr, proc.stderr
    assert not (tmp_path / "state").exists()


def test_the_fm_uuid_is_drawn_once(cxl_fmd_executable, tmp_path):
    """Made under --pbr-manage, mode 0600, and the same at every start
    after, with the option and without."""
    state = tmp_path / "state"
    path = state / "fm-uuid"
    log = serve(cxl_fmd_executable, "-v", "--pbr-manage", "--state-dir",
                str(state))
    assert path.exists(), log
    assert "PBR switches: managed (--pbr-manage)" in log, log
    text = path.read_text()
    assert re.fullmatch(UUID_V4 + "\n", text), text
    assert stat.S_IMODE(path.stat().st_mode) == 0o600
    assert not (state / "fm-uuid.tmp").exists()
    assert f"FM UUID {text.strip()}" in log, log
    made = path.stat().st_mtime_ns

    for args in (("--pbr-manage",), ()):
        log = serve(cxl_fmd_executable, *args, "--state-dir", str(state))
        assert path.read_text() == text
        assert path.stat().st_mtime_ns == made, "written again"
        assert f"FM UUID {text.strip()}" in log, log


def test_no_fm_uuid_is_drawn_without_pbr_manage(cxl_fmd_executable, tmp_path):
    state = tmp_path / "state"
    log = serve(cxl_fmd_executable, "--state-dir", str(state))
    assert state.exists() and not (state / "fm-uuid").exists(), log
    assert "FM UUID" not in log, log


def test_an_fm_uuid_that_is_there_is_read(cxl_fmd_executable, tmp_path):
    state = tmp_path / "state"
    state.mkdir()
    (state / "fm-uuid").write_text(KNOWN.upper() + "\n")
    log = serve(cxl_fmd_executable, "--state-dir", str(state))
    assert f"FM UUID {KNOWN}" in log, log
    assert (state / "fm-uuid").read_text() == KNOWN.upper() + "\n"


@pytest.mark.parametrize("text", ["", "\n", KNOWN[:-1] + "\n", KNOWN + "0\n",
                                  KNOWN.replace("-", "") + "\n",
                                  KNOWN + "\n" + KNOWN + "\n", "not a uuid\n",
                                  "00000000-0000-0000-0000-000000000000\n"],
                         ids=["empty", "newline", "short", "long", "no-hyphens",
                              "two", "words", "nil"])
@pytest.mark.parametrize("manage", [False, True], ids=["observe", "manage"])
def test_a_malformed_fm_uuid_refuses_the_start(cxl_fmd_executable, tmp_path,
                                               text, manage):
    """And is left as it is: a new one would orphan what was claimed."""
    state = tmp_path / "state"
    state.mkdir()
    (state / "fm-uuid").write_text(text)
    proc = run(cxl_fmd_executable, "-M", MOCK, "-p", str(_find_free_port()),
               "--state-dir", str(state),
               *(("--pbr-manage",) if manage else ()))
    assert proc.returncode == 1, proc
    assert f"{state}/fm-uuid does not hold a UUID" in proc.stderr, proc.stderr
    assert "Cannot use the FM UUID" in proc.stderr, proc.stderr
    assert (state / "fm-uuid").read_text() == text
