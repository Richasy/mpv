import os
from pathlib import Path
import subprocess
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parents[2]
CUSTOM_STEPS = REPO_ROOT / "ci" / "winbuild" / "cmake" / "custom_steps.cmake"


def run(cmd, cwd=None, check=True):
    result = subprocess.run(
        cmd,
        cwd=cwd,
        check=False,
        text=True,
        capture_output=True,
    )
    if check and result.returncode != 0:
        raise AssertionError(
            f"Command failed ({result.returncode}): {cmd}\n"
            f"STDOUT:\n{result.stdout}\nSTDERR:\n{result.stderr}"
        )
    return result


def init_git_repo(repo_dir: Path):
    repo_dir.mkdir(parents=True, exist_ok=True)
    run(["git", "init", "-b", "master"], cwd=repo_dir)
    run(["git", "config", "user.name", "Test"], cwd=repo_dir)
    run(["git", "config", "user.email", "test@example.com"], cwd=repo_dir)


def commit_file(repo_dir: Path, filename: str, content: str, message: str) -> str:
    (repo_dir / filename).write_text(content, encoding="utf-8")
    run(["git", "add", filename], cwd=repo_dir)
    run(["git", "commit", "-m", message], cwd=repo_dir)
    return run(["git", "rev-parse", "HEAD"], cwd=repo_dir).stdout.strip()


@unittest.skipIf(os.name == "nt", "Requires Linux/WSL CMake + Ninja + Bash winbuild environment")
class WinbuildPinnedCacheTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def write_project(
        self,
        src_project: Path,
        pkg_name: str,
        remote_repo: Path,
        source_dir: Path,
        install_out: Path,
        *,
        git_tag: str = "",
        git_reset: str = "",
        git_remote_name: str = "",
        patch_cmd: str = "",
        configure_cmd: str = "",
        extra_depends: str = "",
    ):
        src_project.mkdir(parents=True, exist_ok=True)
        # Normalize CRLF when running under WSL against a Windows checkout.
        custom_steps_lf = src_project / "custom_steps.cmake"
        custom_steps_lf.write_bytes(CUSTOM_STEPS.read_bytes().replace(b"\r\n", b"\n"))
        exec_sh = src_project / "exec.sh"
        exec_sh.write_text("#!/bin/bash\neval $*\n", encoding="utf-8")
        exec_sh.chmod(0o755)
        lines = [
            "cmake_minimum_required(VERSION 3.20)",
            "project(winbuild_cache_test NONE)",
            "include(ExternalProject)",
            "set_property(DIRECTORY PROPERTY EP_STEP_TARGETS download)",
            f'set(EXEC "{exec_sh.as_posix()}")',
            f'include("{custom_steps_lf.as_posix()}")',
            f"ExternalProject_Add({pkg_name}",
        ]
        if extra_depends:
            lines.append(f"    DEPENDS {extra_depends}")
        lines.append(f'    GIT_REPOSITORY "{remote_repo.as_posix()}"')
        if git_remote_name:
            lines.append(f"    GIT_REMOTE_NAME {git_remote_name}")
        if git_tag:
            lines.append(f"    GIT_TAG {git_tag}")
        lines.extend([
            f'    SOURCE_DIR "{source_dir.as_posix()}"',
            '    UPDATE_COMMAND ""',
        ])
        if patch_cmd:
            lines.append(f"    PATCH_COMMAND {patch_cmd}")
        if configure_cmd:
            lines.append(f"    CONFIGURE_COMMAND {configure_cmd}")
        else:
            lines.append('    CONFIGURE_COMMAND ""')
        lines.extend([
            '    BUILD_COMMAND ""',
            f'    INSTALL_COMMAND bash -c "cat <SOURCE_DIR>/version.txt > {install_out.as_posix()}"',
            ")",
        ])
        if git_reset:
            lines.append(f'set_property(TARGET {pkg_name} PROPERTY _EP_GIT_RESET "{git_reset}")')
        lines.extend([
            f"force_rebuild_git({pkg_name})",
            f"cleanup({pkg_name} install)",
        ])
        (src_project / "CMakeLists.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")

    def configure_and_build(self, src_project: Path, build_dir: Path, target: str):
        run(
            ["cmake", "-G", "Ninja", "--fresh", "-S", str(src_project), "-B", str(build_dir)],
        )
        run(["ninja", "-C", str(build_dir), f"{target}-download"])
        run(["ninja", "-C", str(build_dir), target])

    def test_pinned_commit_refreshes_shared_source_and_second_arch_cache(self):
        remote = self.root / "remote_pkg"
        init_git_repo(remote)
        commit_a = commit_file(remote, "version.txt", "commit-A\n", "A")
        commit_b = commit_file(remote, "version.txt", "commit-B\n", "B")

        shared_src = self.root / "src_packages" / "demo"
        arch1_proj = self.root / "proj_arch1"
        arch2_proj = self.root / "proj_arch2"
        arch1_build = self.root / "build_x86_64"
        arch2_build = self.root / "build_aarch64"
        arch1_out = self.root / "installed_x86_64.txt"
        arch2_out = self.root / "installed_aarch64.txt"

        # Seed both architectures at commit A.
        self.write_project(arch1_proj, "demo", remote, shared_src, arch1_out, git_tag=commit_a)
        self.write_project(arch2_proj, "demo", remote, shared_src, arch2_out, git_tag=commit_a)
        self.configure_and_build(arch1_proj, arch1_build, "demo")
        self.configure_and_build(arch2_proj, arch2_build, "demo")
        self.assertEqual(arch1_out.read_text(encoding="utf-8").strip(), "commit-A")
        self.assertEqual(arch2_out.read_text(encoding="utf-8").strip(), "commit-A")

        # Update pin to commit B on arch1 while shared_src is still at A.
        self.write_project(arch1_proj, "demo", remote, shared_src, arch1_out, git_tag=commit_b)
        self.configure_and_build(arch1_proj, arch1_build, "demo")
        self.assertEqual(arch1_out.read_text(encoding="utf-8").strip(), "commit-B")
        self.assertEqual(
            run(["git", "-C", str(shared_src), "rev-parse", "HEAD"]).stdout.strip(),
            commit_b,
        )

        # Now arch2 configures with shared_src ALREADY at B, but arch2 stamp still at A.
        self.write_project(arch2_proj, "demo", remote, shared_src, arch2_out, git_tag=commit_b)
        self.configure_and_build(arch2_proj, arch2_build, "demo")
        self.assertEqual(arch2_out.read_text(encoding="utf-8").strip(), "commit-B")
        arch2_installed = (arch2_build / "demo-prefix" / "src" / "demo-stamp" / "INSTALLED_HEAD").read_text(encoding="utf-8").strip()
        self.assertEqual(arch2_installed, commit_b)

    def test_failed_configure_does_not_certify_installed_head(self):
        remote = self.root / "remote_fail"
        init_git_repo(remote)
        commit_a = commit_file(remote, "version.txt", "commit-A\n", "A")
        commit_b = commit_file(remote, "version.txt", "commit-B\n", "B")

        src_dir = self.root / "src_packages" / "fail_demo"
        proj = self.root / "proj_fail"
        build = self.root / "build_fail"
        out = self.root / "installed_fail.txt"

        self.write_project(proj, "fail_demo", remote, src_dir, out, git_tag=commit_a)
        self.configure_and_build(proj, build, "fail_demo")
        self.assertEqual(out.read_text(encoding="utf-8").strip(), "commit-A")

        # Update pin to B with a failing configure step.
        self.write_project(
            proj, "fail_demo", remote, src_dir, out,
            git_tag=commit_b, configure_cmd="false",
        )
        run(["cmake", "-G", "Ninja", "--fresh", "-S", str(proj), "-B", str(build)])
        run(["ninja", "-C", str(build), "fail_demo-download"])
        failed = run(["ninja", "-C", str(build), "fail_demo"], check=False)
        self.assertNotEqual(failed.returncode, 0)
        stamp_dir = build / "fail_demo-prefix" / "src" / "fail_demo-stamp"
        self.assertFalse((stamp_dir / "INSTALLED_HEAD").exists())
        self.assertFalse((stamp_dir / "fail_demo-install").exists())
        self.assertEqual(out.read_text(encoding="utf-8").strip(), "commit-A")

        # Fixing configure must now build and certify commit B as installed.
        self.write_project(proj, "fail_demo", remote, src_dir, out, git_tag=commit_b)
        self.configure_and_build(proj, build, "fail_demo")
        self.assertEqual(out.read_text(encoding="utf-8").strip(), "commit-B")
        self.assertEqual((stamp_dir / "INSTALLED_HEAD").read_text(encoding="utf-8").strip(), commit_b)

    def test_detached_pin_transition_to_branch_tracks_remote_ref(self):
        remote = self.root / "remote_trans"
        init_git_repo(remote)
        commit_a = commit_file(remote, "version.txt", "commit-A\n", "A")

        src_dir = self.root / "src_packages" / "trans_demo"
        proj = self.root / "proj_trans"
        build = self.root / "build_trans"
        out = self.root / "installed_trans.txt"

        # Start at detached pin A (local master also points at A from clone).
        self.write_project(proj, "trans_demo", remote, src_dir, out, git_tag=commit_a)
        self.configure_and_build(proj, build, "trans_demo")
        self.assertEqual(out.read_text(encoding="utf-8").strip(), "commit-A")

        # Advance remote master to B and switch recipe to GIT_TAG master without GIT_REMOTE_NAME.
        commit_b = commit_file(remote, "version.txt", "commit-B\n", "B")
        self.write_project(proj, "trans_demo", remote, src_dir, out, git_tag="master")
        run(["cmake", "-G", "Ninja", "--fresh", "-S", str(proj), "-B", str(build)])
        run(["ninja", "-C", str(build), "trans_demo-force-update"])
        self.assertEqual(run(["git", "-C", str(src_dir), "rev-parse", "HEAD"]).stdout.strip(), commit_b)
        run(["ninja", "-C", str(build), "trans_demo"])
        self.assertEqual(out.read_text(encoding="utf-8").strip(), "commit-B")

    def test_reset_head_unwinds_local_patch_commit_and_detects_branch_advance(self):
        # Part 1: GIT_RESET package that creates a local patch commit (vulkan-shaped).
        remote_v = self.root / "remote_vulkan"
        init_git_repo(remote_v)
        pin_sha = commit_file(remote_v, "version.txt", "pinned\n", "pinned")
        commit_file(remote_v, "version.txt", "newer-main\n", "newer-main")

        src_v = self.root / "src_packages" / "vulkan_demo"
        proj_v = self.root / "proj_v"
        build_v = self.root / "build_v"
        out_v = self.root / "installed_v.txt"
        patch_cmd = (
            'bash -c "cd <SOURCE_DIR> && echo patched > version.txt && '
            'git add version.txt && git -c user.name=T -c user.email=t@e commit -m local-patch"'
        )
        self.write_project(
            proj_v, "vulkan_demo", remote_v, src_v, out_v,
            git_remote_name="origin", git_tag="master", git_reset=pin_sha,
            patch_cmd=patch_cmd,
        )
        self.configure_and_build(proj_v, build_v, "vulkan_demo")
        self.assertEqual(out_v.read_text(encoding="utf-8").strip(), "patched")
        # postremovebuild must unwind the local patch commit back to pin_sha.
        self.assertEqual(
            run(["git", "-C", str(src_v), "rev-parse", "HEAD"]).stdout.strip(),
            pin_sha,
        )
        # Drifting live HEAD manually must not corrupt stamp HEAD when reset_head.sh runs.
        run(["git", "-C", str(src_v), "checkout", "--detach", "origin/master"])
        reset_script = build_v / "vulkan_demo-prefix" / "src" / "vulkan_demo-stamp" / "reset_head.sh"
        run([str(reset_script)])
        self.assertEqual(
            run(["git", "-C", str(src_v), "rev-parse", "HEAD"]).stdout.strip(),
            pin_sha,
        )
        self.assertEqual(
            (build_v / "vulkan_demo-prefix" / "src" / "vulkan_demo-stamp" / "HEAD").read_text(encoding="utf-8").strip(),
            pin_sha,
        )

        # Part 2: Branch-tracking package without GIT_REMOTE_NAME (whisper-shaped).
        remote_w = self.root / "remote_whisper"
        init_git_repo(remote_w)
        commit_file(remote_w, "version.txt", "branch-1\n", "b1")

        src_w = self.root / "src_packages" / "whisper_demo"
        proj_w = self.root / "proj_w"
        build_w = self.root / "build_w"
        out_w = self.root / "installed_w.txt"
        self.write_project(proj_w, "whisper_demo", remote_w, src_w, out_w, git_tag="master")
        self.configure_and_build(proj_w, build_w, "whisper_demo")
        self.assertEqual(out_w.read_text(encoding="utf-8").strip(), "branch-1")

        commit_b2 = commit_file(remote_w, "version.txt", "branch-2\n", "b2")
        run(["ninja", "-C", str(build_w), "whisper_demo-force-update"])
        self.assertEqual(
            run(["git", "-C", str(src_w), "rev-parse", "HEAD"]).stdout.strip(),
            commit_b2,
        )
        # Unbuilt revision must not be certified in HEAD stamp before build completes.
        self.assertFalse((build_w / "whisper_demo-prefix" / "src" / "whisper_demo-stamp" / "HEAD").exists())
        run(["ninja", "-C", str(build_w), "whisper_demo"])
        self.assertEqual(out_w.read_text(encoding="utf-8").strip(), "branch-2")

    def test_configure_time_patch_survives_dependency_rebuild_and_interrupted_build(self):
        remote_fc = self.root / "remote_fc"
        init_git_repo(remote_fc)
        pin_fc = commit_file(remote_fc, "version.txt", "unpatched\n", "base")

        patch_file = self.root / "fc.patch"
        patch_file.write_text(
            "--- a/version.txt\n+++ b/version.txt\n@@ -1 +1 @@\n-unpatched\n+patched\n",
            encoding="utf-8",
        )
        src_fc = self.root / "src_packages" / "fc_demo"
        proj_fc = self.root / "proj_fc"
        build_fc = self.root / "build_fc"
        out_fc = self.root / "installed_fc.txt"
        configure_cmd = (
            f'git -C <SOURCE_DIR> checkout -- .\n'
            f'    COMMAND git -C <SOURCE_DIR> apply --ignore-whitespace "{patch_file.as_posix()}"'
        )
        self.write_project(
            proj_fc, "fc_demo", remote_fc, src_fc, out_fc,
            git_remote_name="origin", git_tag=pin_fc, git_reset=pin_fc,
            patch_cmd='""', configure_cmd=configure_cmd,
        )
        self.configure_and_build(proj_fc, build_fc, "fc_demo")
        self.assertEqual(out_fc.read_text(encoding="utf-8").strip(), "patched")
        # postremovebuild restored clean source.
        self.assertEqual((src_fc / "version.txt").read_text(encoding="utf-8").strip(), "unpatched")

        # Simulate dependency-triggered reconfigure without re-running patch stamp.
        stamp_dir = build_fc / "fc_demo-prefix" / "src" / "fc_demo-stamp"
        for s in ("fc_demo-configure", "fc_demo-build", "fc_demo-install", "fc_demo-done", "fc_demo-postremovebuild"):
            (stamp_dir / s).unlink(missing_ok=True)
        self.configure_and_build(proj_fc, build_fc, "fc_demo")
        self.assertEqual(out_fc.read_text(encoding="utf-8").strip(), "patched")

        # Simulate an interrupted prior build that left the patch already applied in source.
        run(["git", "-C", str(src_fc), "apply", "--ignore-whitespace", str(patch_file)])
        for s in ("fc_demo-configure", "fc_demo-build", "fc_demo-install", "fc_demo-done", "fc_demo-postremovebuild"):
            (stamp_dir / s).unlink(missing_ok=True)
        self.configure_and_build(proj_fc, build_fc, "fc_demo")
        self.assertEqual(out_fc.read_text(encoding="utf-8").strip(), "patched")


if __name__ == "__main__":
    unittest.main()
