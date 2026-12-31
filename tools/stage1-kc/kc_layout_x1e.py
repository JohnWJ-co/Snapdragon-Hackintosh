"""让 DVM 布局检查使用裁剪后的 KC 头部大小与完整的 X1E 保留清单，保留原始文件的成员地址。"""
import os
import sys
from pathlib import Path

KEEP_ANCHOR = "roots = (ROOT / 'configs/kc-keep.txt').read_text().split()"


def _parse_keep_lines(text: str) -> list[str]:
    out = []
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if line:
            out.extend(line.split())
    return out


def parse_extra_keeps(argv: list[str], env: dict[str, str] | None = None) -> tuple[list[str], list[str]]:
    """Extract optional --keep-id / --keep-file flags and X1E_LAYOUT_KEEP_LIST env var."""
    cleaned: list[str] = []
    extra: list[str] = []
    seen: set[str] = set()

    def add_id(bundle_id: str) -> None:
        bid = bundle_id.strip()
        if bid and bid not in seen:
            seen.add(bid)
            extra.append(bid)

    idx = 0
    while idx < len(argv):
        arg = argv[idx]
        if arg == "--keep-id":
            if idx + 1 >= len(argv):
                raise ValueError("--keep-id requires a bundle identifier")
            add_id(argv[idx + 1])
            idx += 2
        elif arg.startswith("--keep-id="):
            add_id(arg.split("=", 1)[1])
            idx += 1
        elif arg == "--keep-file":
            if idx + 1 >= len(argv):
                raise ValueError("--keep-file requires a path")
            for bid in _parse_keep_lines(Path(argv[idx + 1]).read_text()):
                add_id(bid)
            idx += 2
        elif arg.startswith("--keep-file="):
            for bid in _parse_keep_lines(Path(arg.split("=", 1)[1]).read_text()):
                add_id(bid)
            idx += 1
        else:
            cleaned.append(arg)
            idx += 1

    src_env = os.environ if env is None else env
    env_list = src_env.get("X1E_LAYOUT_KEEP_LIST", "")
    if env_list:
        for bid in _parse_keep_lines(env_list):
            add_id(bid)

    return cleaned, extra


def inject_extra_keeps(source: str, extra_keeps: list[str]) -> str:
    """Inject X1E extra keep roots into kc27-layout.py so its overlap check covers all X1E kept kexts."""
    if not extra_keeps:
        return source
    if KEEP_ANCHOR not in source:
        raise RuntimeError(f"Expected anchor {KEEP_ANCHOR!r} not found in kc27-layout.py")
    replacement = f"{KEEP_ANCHOR} + {extra_keeps!r}"
    return source.replace(KEEP_ANCHOR, replacement, 1)


def main() -> None:
    cleaned_argv, extra_keeps = parse_extra_keeps(sys.argv[1:])
    if not cleaned_argv:
        raise SystemExit("usage: kc_layout_x1e.py <dvm_dir> [kc27-layout.py args...] [--keep-id ID] [--keep-file FILE]")
    dvm = Path(cleaned_argv[0])
    layout_args = cleaned_argv[1:]
    sys.path.insert(0, str(dvm / "scripts"))
    import fileset_kc

    class OutputLayout(fileset_kc.Kernelcache):
        def __init__(self, data):
            super().__init__(data)
            # 26C60 vma2 的 218 个成员占两页头。kc-build.py 重建一页头，
            # 最终命令超出 0x4000 时会拒绝输出。末端和所有 kext 的占用区间照旧。
            text = next(s for s in self.segments if s["name"] == "__TEXT")
            prelink = next(s for s in self.segments if s["name"] == "__PRELINK_TEXT")
            if text["size"] not in (0x4000, 0x8000) or prelink["va"] != self.base + text["size"]:
                raise ValueError("Unexpected KC header layout")
            prelink["size"] += text["size"] - 0x4000
            prelink["va"] = self.base + 0x4000
            text["size"] = 0x4000

    fileset_kc.Kernelcache = OutputLayout
    layout_script = dvm / "k27/kc27-layout.py"
    source = inject_extra_keeps(layout_script.read_text(), extra_keeps)
    sys.argv = [str(layout_script), *layout_args]
    exec(compile(source, str(layout_script), "exec"), {"__name__": "__main__", "__file__": str(layout_script)})


if __name__ == "__main__":
    main()
