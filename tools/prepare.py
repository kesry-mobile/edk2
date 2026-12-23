#!/usr/bin/env python3
"""V168 UEFI 的构建树准备：按 UPSTREAM.toml 取出上游（固定 commit）、初始化子模块、叠上 overlay/。

只在 CI 或构建机上运行（项目规则：本地不做编译）。用法：

    tools/prepare.py [--work DIR] [--proxy https://gh-proxy.com/https://github.com/]

取上游时先直连 GitHub，失败再走 --proxy 指定的代理。

产出：<work>/Mu-Silicium —— 可以直接在其根目录执行 `python3 build_uefi.py -d v168` 的完整源码树。
规则：
  * overlay/ 里的文件按「相对上游树根的路径」复制过去，路径与上游同名时默认拒绝，
    只有登记在 UPSTREAM.toml 的 [overlay].override 里才允许覆盖；
  * patches/ 里的 *.patch 按文件名顺序用 `git apply` 打到上游树上（目前为空）。
"""

import argparse
import os
import shutil
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OVERLAY = ROOT / "overlay"
PATCHES = ROOT / "patches"


def log(message: str) -> None:
    print(f"[prepare] {message}", flush=True)


def run(cmd, cwd=None, env=None, check=True):
    log(" ".join(str(part) for part in cmd))
    return subprocess.run([str(part) for part in cmd], cwd=cwd, env=env, check=check)


def git_env(proxy: str | None) -> dict:
    """代理存在时，用 insteadOf 把 https://github.com/ 开头的地址整体改走代理（含子模块）。"""
    env = os.environ.copy()
    if proxy:
        config = f"url.{proxy}https://github.com/.insteadOf=https://github.com/"
        previous = env.get("GIT_CONFIG_PARAMETERS", "")
        env["GIT_CONFIG_PARAMETERS"] = (previous + " " if previous else "") + f"'{config}'"
    return env


def load_upstream() -> dict:
    with open(ROOT / "UPSTREAM.toml", "rb") as handle:
        return tomllib.load(handle)


def fetch_upstream(work: Path, project: dict, proxy: str | None) -> Path:
    tree = work / "Mu-Silicium"
    commit = project["commit"]
    env = git_env(proxy)

    if not (tree / ".git").exists():
        tree.mkdir(parents=True, exist_ok=True)
        run(["git", "init", "-q"], cwd=tree)
        run(["git", "remote", "add", "origin", project["url"]], cwd=tree)

    run(["git", "fetch", "--depth", "1", "origin", commit], cwd=tree, env=env)
    run(["git", "checkout", "--force", "--detach", "FETCH_HEAD"], cwd=tree, env=env)
    run(["git", "clean", "-fdxq"], cwd=tree, env=env)
    run(["git", "submodule", "update", "--init", "--recursive", "--depth", "1"], cwd=tree, env=env)
    return tree


def apply_overlay(tree: Path, config: dict) -> int:
    allowed = set(config.get("overlay", {}).get("override", []))
    count = 0

    for source in sorted(OVERLAY.rglob("*")):
        if not source.is_file():
            continue
        relative = source.relative_to(OVERLAY).as_posix()
        target = tree / relative
        if target.exists() and relative not in allowed:
            raise SystemExit(
                f"[prepare] 拒绝覆盖上游文件 {relative}；确实需要时请登记到 UPSTREAM.toml 的 [overlay].override"
            )
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
        count += 1

    log(f"overlay: {count} 个文件")
    return count


def apply_patches(tree: Path) -> int:
    if not PATCHES.is_dir():
        return 0
    patches = sorted(PATCHES.glob("*.patch"))
    for patch in patches:
        run(["git", "apply", "--check", str(patch)], cwd=tree)
        run(["git", "apply", str(patch)], cwd=tree)
    log(f"patches: {len(patches)} 个")
    return len(patches)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--work", default=str(ROOT / "work"), help="构建树所在目录（默认 work/）")
    parser.add_argument("--proxy", default=None, help="GitHub 代理前缀，例如 https://gh-proxy.com/https://github.com/")
    parser.add_argument("--overlay-only", action="store_true", help="不碰 git，只重新叠 overlay 和 patches")
    args = parser.parse_args()

    config = load_upstream()
    project = config["project"]
    work = Path(args.work).resolve()

    if not args.overlay_only:
        attempts = [None] + ([args.proxy] if args.proxy else [])
        for index, proxy in enumerate(attempts):
            try:
                tree = fetch_upstream(work, project, proxy)
                break
            except subprocess.CalledProcessError as error:
                log(f"取上游失败（{'直连' if proxy is None else '代理 ' + proxy}）：{error}")
                if index == len(attempts) - 1:
                    raise
    else:
        tree = work / "Mu-Silicium"

    apply_overlay(tree, config)
    apply_patches(tree)

    # 自检：能找到平台包、构建脚本和配置
    for required in ("Platforms/V168/v168Pkg/DeviceBuild.py", "Platforms/V168/v168Pkg/v168.dsc",
                     "Resources/Configs/v168.toml", "build_uefi.py", "Mu_Basecore/MdePkg/MdePkg.dec"):
        if not (tree / required).is_file():
            raise SystemExit(f"[prepare] 构建树缺少 {required}")
    log(f"就绪：{tree}（上游 {project['name']} @ {project['commit'][:12]}）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
