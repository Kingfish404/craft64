#!/usr/bin/env python3
"""V2 helper module for craft64-app: craft64rc, .deb/.apk/.AppImage install/upgrade,
binfmt-profiles.ini generation, and systemd-run --user --scope cgroup v2 helpers."""
import configparser
import json
import os
import re
import shlex
import shutil
import struct
import subprocess
import tempfile
import time
import zipfile
from pathlib import Path

ALLOWED_GPUS = frozenset({"virgl", "thunk", "sw"})
ALLOWED_CGROUP_MODES = frozenset({"auto", "on", "off"})
ENV_NAME_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
UNIT_SAFE_RE = re.compile(r"[^A-Za-z0-9_.-]+")


def xdg_config_home():
	return Path(os.environ.get("XDG_CONFIG_HOME") or (Path.home() / ".config"))


def rc_file_paths():
	sys_rc = Path(os.environ.get("CRAFT64_RC_SYSTEM") or "/etc/craft64/craft64rc")
	usr_rc = Path(os.environ.get("CRAFT64_RC_USER") or (xdg_config_home() / "craft64/craft64rc"))
	return [sys_rc, usr_rc]


def _apply_rc_section(out, section, label):
	for key, raw_val in section.items():
		val = raw_val.strip()
		if key == "gpu":
			items = [x.strip() for x in val.split(",") if x.strip()]
			if items and all(x in ALLOWED_GPUS for x in items):
				out["gpu"] = items
			else:
				out["warnings"].append(f"{label}: invalid gpu list '{val}'")
		elif key == "rootfs":
			out["rootfs"] = val if val else None
		elif key == "runtime_args":
			try:
				out["runtime_args"].extend(shlex.split(val))
			except ValueError as exc:
				out["warnings"].append(f"{label}: invalid runtime_args ({exc})")
		elif key in ("args", "extra_args"):
			try:
				out["args"].extend(shlex.split(val))
			except ValueError as exc:
				out["warnings"].append(f"{label}: invalid {key} ({exc})")
		elif key == "unset_env":
			for name in (x.strip() for x in val.split(",") if x.strip()):
				if ENV_NAME_RE.match(name):
					out["env"].pop(name, None)
					if name not in out["unset_env"]:
						out["unset_env"].append(name)
				else:
					out["warnings"].append(f"{label}: invalid env name in unset_env: '{name}'")
		elif key.startswith("env."):
			env_k = key[4:]
			if ENV_NAME_RE.match(env_k):
				out["env"][env_k] = val
				if env_k in out["unset_env"]:
					out["unset_env"].remove(env_k)
			else:
				out["warnings"].append(f"{label}: invalid env key '{key}'")
		elif key == "cgroup":
			if val in ALLOWED_CGROUP_MODES:
				out["cgroup"] = val
			else:
				out["warnings"].append(f"{label}: invalid cgroup mode '{val}' (expected auto|on|off)")
		else:
			out["warnings"].append(f"{label}: unknown craft64rc key '{key}'")


def load_craft64rc(app_id=None):
	out = {
		"files": [], "gpu": None, "rootfs": None,
		"runtime_args": [], "args": [], "env": {}, "unset_env": [],
		"cgroup": None, "warnings": [],
	}
	for rc_path in rc_file_paths():
		if not rc_path.is_file():
			continue
		cp = configparser.RawConfigParser(interpolation=None)
		cp.optionxform = str
		try:
			cp.read(rc_path, encoding="utf-8")
		except (OSError, configparser.Error) as exc:
			out["warnings"].append(f"failed to parse {rc_path}: {exc}")
			continue
		out["files"].append(str(rc_path))
		if cp.has_section("defaults"):
			_apply_rc_section(out, cp["defaults"], f"{rc_path}[defaults]")
		if app_id and cp.has_section(f"app:{app_id}"):
			_apply_rc_section(out, cp[f"app:{app_id}"], f"{rc_path}[app:{app_id}]")
	return out


def cgroup_mode(rc_cfg):
	env_val = (os.environ.get("CRAFT64_CGROUP") or "").strip().lower()
	if env_val in ALLOWED_CGROUP_MODES:
		return env_val
	if rc_cfg and rc_cfg.get("cgroup") in ALLOWED_CGROUP_MODES:
		return rc_cfg["cgroup"]
	return "auto"


_SYSTEMD_SCOPE_CACHE = {}


def detect_systemd_user_scope():
	rdir = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
	dbus = os.environ.get("DBUS_SESSION_BUS_ADDRESS") or ""
	cache_key = (rdir, dbus, os.environ.get("PATH") or "")
	if cache_key in _SYSTEMD_SCOPE_CACHE:
		return _SYSTEMD_SCOPE_CACHE[cache_key]
	srun = shutil.which("systemd-run")
	sctl = shutil.which("systemctl")
	if not srun or not sctl or not Path("/sys/fs/cgroup/cgroup.controllers").is_file():
		_SYSTEMD_SCOPE_CACHE[cache_key] = None
		return None
	if not dbus and not (Path(rdir) / "bus").is_socket():
		_SYSTEMD_SCOPE_CACHE[cache_key] = None
		return None
	try:
		res = subprocess.run(
			[sctl, "--user", "show-environment"],
			stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1.5, check=False,
		)
		val = srun if res.returncode == 0 else None
	except (OSError, subprocess.SubprocessError):
		val = None
	_SYSTEMD_SCOPE_CACHE[cache_key] = val
	return val


def make_scope_unit(iid):
	safe = UNIT_SAFE_RE.sub("-", iid).strip("-")
	return f"craft64-app-{safe}.scope"


def wrap_with_systemd_scope(cmd, app_id, app_name, iid, systemd_run_bin):
	unit = make_scope_unit(iid)
	wrapped = [
		systemd_run_bin, "--user", "--scope",
		f"--unit={unit}", f"--description=CRaft64 {app_name} ({app_id})",
		"--quiet", "--", *cmd,
	]
	return wrapped, unit


def find_cgroup_scope_dir(cgroup_unit, main_pid=None):
	if not cgroup_unit:
		return None
	cg_root = Path("/sys/fs/cgroup")
	if not cg_root.is_dir():
		return None
	if isinstance(main_pid, int) and main_pid > 1:
		try:
			for line in Path(f"/proc/{main_pid}/cgroup").read_text(encoding="utf-8", errors="replace").splitlines():
				if line.startswith("0::/"):
					rel = line[4:].strip()
					cand = cg_root / rel
					if cand.name == cgroup_unit and (cand / "cgroup.procs").is_file():
						return cand
		except OSError:
			pass
	uid = os.getuid()
	user_svc = cg_root / f"user.slice/user-{uid}.slice/user@{uid}.service"
	if not user_svc.is_dir():
		return None
	for slice_name in ("app.slice", "background.slice", ""):
		cand = (user_svc / slice_name / cgroup_unit) if slice_name else (user_svc / cgroup_unit)
		if (cand / "cgroup.procs").is_file():
			return cand
	try:
		for p in user_svc.glob(f"*/*/{cgroup_unit}/cgroup.procs"):
			return p.parent
	except OSError:
		pass
	return None


def read_cgroup_scope_pids(cgroup_unit, main_pid=None):
	cdir = find_cgroup_scope_dir(cgroup_unit, main_pid=main_pid)
	if cdir is None:
		return None
	try:
		raw = (cdir / "cgroup.procs").read_text(encoding="utf-8", errors="replace")
	except OSError:
		return None
	pids = []
	for line in raw.splitlines():
		s = line.strip()
		if s.isdigit():
			pids.append(int(s))
	return pids


def parse_simple_desktop(path):
	out, in_main = {}, False
	try:
		lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
	except OSError:
		return out
	for line in lines:
		s = line.strip()
		if not s or s.startswith("#"):
			continue
		if s.startswith("["):
			in_main = (s == "[Desktop Entry]")
		elif in_main and "=" in s:
			k, v = s.split("=", 1)
			out.setdefault(k.strip(), v.strip())
	return out


def extract_desktop_exec_token(exec_line):
	try:
		tokens = shlex.split(exec_line)
	except ValueError:
		return ""
	i = 0
	if i < len(tokens) and os.path.basename(tokens[i]) == "env":
		i += 1
		while i < len(tokens) and (tokens[i].startswith("-") or "=" in tokens[i]):
			i += 1
	while i < len(tokens) and "=" in tokens[i] and not tokens[i].startswith("/"):
		i += 1
	return tokens[i] if i < len(tokens) else ""


def find_appimage_squashfs_offset(pkg_path):
	try:
		with open(pkg_path, "rb") as f:
			hdr = f.read(64)
			if len(hdr) < 64 or hdr[:4] != b"\x7fELF":
				return None
			if hdr[4] == 2 and hdr[5] == 1:
				shoff = struct.unpack_from("<Q", hdr, 40)[0]
				shentsize, shnum = struct.unpack_from("<HH", hdr, 58)
				if shoff > 0 and shentsize > 0 and shnum > 0:
					cand = shoff + shentsize * shnum
					f.seek(cand)
					if f.read(4) == b"hsqs":
						return cand
			elif hdr[4] == 1 and hdr[5] == 1:
				shoff = struct.unpack_from("<I", hdr, 32)[0]
				shentsize, shnum = struct.unpack_from("<HH", hdr, 46)
				if shoff > 0 and shentsize > 0 and shnum > 0:
					cand = shoff + shentsize * shnum
					f.seek(cand)
					if f.read(4) == b"hsqs":
						return cand
			f.seek(0)
			pos, overlap = 0, b""
			while True:
				chunk = f.read(65536)
				if not chunk:
					break
				buf = overlap + chunk
				idx = buf.find(b"hsqs")
				if idx != -1:
					off = pos - len(overlap) + idx
					if off >= 64:
						return off
				pos += len(chunk)
				overlap = buf[-4:]
	except OSError:
		return None
	return None


def detect_package_format(pkg_path):
	low = pkg_path.name.lower()
	if low.endswith(".deb"):
		return "deb"
	if low.endswith(".apk"):
		return "apk"
	if low.endswith(".appimage"):
		return "appimage"
	if find_appimage_squashfs_offset(pkg_path) is not None:
		return "appimage"
	return None


def extract_apk_metadata(apk_path, dest_dir, override_name=None, fallback_name=None):
	name = override_name or fallback_name or apk_path.stem
	wm_class, icon_rel, icon_zip_path = None, None, None
	aapt = shutil.which("aapt2") or shutil.which("aapt")
	if aapt:
		res = subprocess.run([aapt, "dump", "badging", str(apk_path)], capture_output=True, text=True, check=False)
		if res.returncode == 0:
			m_pkg = re.search(r"package:\s+name='([^']+)'", res.stdout)
			if m_pkg:
				wm_class = m_pkg.group(1)
			if not override_name:
				m_lbl = re.search(r"application-label:'([^']+)'", res.stdout)
				if m_lbl:
					name = m_lbl.group(1)
			icons = re.findall(r"application-icon-\d+:'([^']+\.png)'", res.stdout)
			if icons:
				icon_zip_path = icons[-1]
	try:
		with zipfile.ZipFile(apk_path, "r") as zf:
			chosen = icon_zip_path if (icon_zip_path and icon_zip_path in zf.namelist()) else None
			if not chosen:
				cands = [i for i in zf.infolist() if i.filename.endswith(".png") and ("ic_launcher" in i.filename or "mipmap" in i.filename)]
				if cands:
					cands.sort(key=lambda i: ("xxxhdpi" in i.filename, "xxhdpi" in i.filename, "ic_launcher" in i.filename, i.file_size))
					chosen = cands[-1].filename
			if chosen:
				(dest_dir / "icon.png").write_bytes(zf.read(chosen))
				icon_rel = "icon.png"
	except zipfile.BadZipFile:
		pass
	return name, wm_class, icon_rel


def _find_icon_in_tree(root):
	dir_icon = root / ".DirIcon"
	if dir_icon.is_file():
		try:
			real = dir_icon.resolve()
			real.relative_to(root.resolve())
			return str(real.relative_to(root.resolve()))
		except (OSError, ValueError):
			pass
	for ext in ("*.png", "*.svg"):
		icons = (
			sorted(root.glob(ext))
			+ sorted(root.glob(f"usr/share/icons/**/{ext}"))
			+ sorted(root.glob(f"usr/share/pixmaps/{ext}"))
		)
		icons = [p for p in icons if p.is_file()]
		if icons:
			icons.sort(key=lambda p: ("256" in str(p), "512" in str(p), "128" in str(p), p.stat().st_size))
			return str(icons[-1].relative_to(root))
	return None


def _find_elf_exec_in_tree(root, desk_exec, search_dirs):
	if desk_exec:
		raw_cmd = extract_desktop_exec_token(desk_exec)
		if raw_cmd:
			for cand in (root / raw_cmd.lstrip("/"), root / "usr/bin" / os.path.basename(raw_cmd)):
				if cand.is_file() and os.access(cand, os.X_OK):
					return str(cand.relative_to(root))
	for rel in search_dirs:
		sdir = root / rel if rel else root
		if not sdir.is_dir():
			continue
		for f in sorted(sdir.rglob("*")):
			if f.is_file() and not f.is_symlink() and os.access(f, os.X_OK):
				try:
					if f.read_bytes()[:4] == b"\x7fELF":
						return str(f.relative_to(root))
				except OSError:
					pass
	return None


def extract_package_into_slot(pkg, fmt, slot_dir, app_id, override_name=None, craft64_bin=None, rel_prefix="current"):
	slot_dir.mkdir(parents=True, exist_ok=True)
	pfx = f"{rel_prefix}/" if rel_prefix else ""

	if fmt == "apk":
		shutil.copy2(pkg, slot_dir / "app.apk")
		name, wm_class, icon_rel = extract_apk_metadata(slot_dir / "app.apk", slot_dir, override_name=override_name, fallback_name=pkg.stem)
		manifest = {"schema": 1, "id": app_id, "name": name, "domain": "android-apk", "apk": f"{pfx}app.apk"}
		if icon_rel:
			manifest["icon"] = f"{pfx}{icon_rel}"
		if wm_class:
			manifest["wm_class"] = wm_class
		return manifest

	if fmt == "deb":
		dpkg_deb = shutil.which("dpkg-deb")
		if not dpkg_deb:
			raise FileNotFoundError("dpkg-deb is required to unpack .deb packages")
		x_res = subprocess.run([dpkg_deb, "-x", str(pkg), str(slot_dir)], capture_output=True, text=True, check=False)
		if x_res.returncode != 0:
			raise RuntimeError(f"dpkg-deb -x failed: {x_res.stderr.strip()}")
		desktop_files = sorted(slot_dir.glob("usr/share/applications/*.desktop"))
		desk = parse_simple_desktop(desktop_files[0]) if desktop_files else {}
		pkg_name = pkg.stem.split("_")[0]
		f_res = subprocess.run([dpkg_deb, "-f", str(pkg), "Package"], capture_output=True, text=True, check=False)
		if f_res.returncode == 0 and f_res.stdout.strip():
			pkg_name = f_res.stdout.strip()
		name = override_name or desk.get("Name") or pkg_name
		exec_rel = _find_elf_exec_in_tree(slot_dir, desk.get("Exec"), ("opt", "usr/bin", "usr/local/bin"))
		if exec_rel is None:
			raise RuntimeError("could not detect an executable ELF inside .deb (extract manually and write app.json)")
		icon_rel = _find_icon_in_tree(slot_dir)
		manifest = {"schema": 1, "id": app_id, "name": name, "domain": "linux", "exec": f"{pfx}{exec_rel}"}
		if icon_rel:
			manifest["icon"] = f"{pfx}{icon_rel}"
		if desk.get("StartupWMClass"):
			manifest["wm_class"] = desk["StartupWMClass"]
		if desk.get("MimeType"):
			mimes = [m for m in desk["MimeType"].split(";") if m]
			if mimes:
				manifest["mime_types"] = mimes
		return manifest

	if fmt == "appimage":
		offset = find_appimage_squashfs_offset(pkg)
		unsq = shutil.which("unsquashfs")
		extracted = False
		if offset is not None and unsq:
			res = subprocess.run(
				[unsq, "-o", str(offset), "-d", str(slot_dir), "-f", str(pkg)],
				capture_output=True, text=True, check=False,
			)
			if res.returncode == 0:
				extracted = True
		if not extracted:
			if not craft64_bin or not Path(craft64_bin).is_file():
				raise FileNotFoundError("unsquashfs (squashfs-tools) or craft64 binary is required to unpack .AppImage packages")
			with tempfile.TemporaryDirectory(prefix=".appimage-extract-", dir=slot_dir.parent) as tmp_ex:
				tmp_bin = Path(tmp_ex) / pkg.name
				shutil.copy2(pkg, tmp_bin)
				os.chmod(tmp_bin, 0o755)
				res = subprocess.run(
					[craft64_bin, "--desktop", "--", str(tmp_bin), "--appimage-extract"],
					cwd=tmp_ex, capture_output=True, text=True, check=False,
				)
				sq_root = Path(tmp_ex) / "squashfs-root"
				if res.returncode != 0 or not sq_root.is_dir():
					raise RuntimeError(f"AppImage extraction failed: {res.stderr.strip() or res.stdout.strip()}")
				for item in sq_root.iterdir():
					shutil.move(str(item), str(slot_dir / item.name))

		desktop_files = sorted(slot_dir.glob("*.desktop")) + sorted(slot_dir.glob("usr/share/applications/*.desktop"))
		desk = parse_simple_desktop(desktop_files[0]) if desktop_files else {}
		name = override_name or desk.get("Name") or pkg.stem
		exec_rel = _find_elf_exec_in_tree(slot_dir, desk.get("Exec"), ("usr/bin", "opt", ""))
		if exec_rel is None:
			apprun = slot_dir / "AppRun"
			if apprun.is_file() and os.access(apprun, os.X_OK):
				exec_rel = "AppRun"
		if exec_rel is None:
			raise RuntimeError("could not detect an executable target inside .AppImage")
		icon_rel = _find_icon_in_tree(slot_dir)
		manifest = {"schema": 1, "id": app_id, "name": name, "domain": "linux", "exec": f"{pfx}{exec_rel}"}
		if (slot_dir / "usr/lib").is_dir() and any((slot_dir / "usr/lib").glob("*.so*")):
			manifest["ld_library_path"] = [f"{pfx}usr/lib"]
		if icon_rel:
			manifest["icon"] = f"{pfx}{icon_rel}"
		if desk.get("StartupWMClass"):
			manifest["wm_class"] = desk["StartupWMClass"]
		if desk.get("MimeType"):
			mimes = [m for m in desk["MimeType"].split(";") if m]
			if mimes:
				manifest["mime_types"] = mimes
		return manifest

	raise ValueError(f"unsupported package format: {fmt}")


def next_slot_name(app_dir):
	cur = app_dir / "current"
	if cur.is_symlink():
		try:
			target = os.readlink(cur)
			if target == "slot-a":
				return "slot-b", "slot-a"
			if target == "slot-b":
				return "slot-a", "slot-b"
		except OSError:
			pass
	return "slot-a", None


def commit_slot_swap(app_dir, target_slot, new_manifest, prev_slot=None):
	tmp_link = app_dir / f".current.new.{os.getpid()}"
	tmp_link.unlink(missing_ok=True)
	os.symlink(target_slot, tmp_link)
	os.replace(tmp_link, app_dir / "current")

	tmp_m = app_dir / f".app.json.new.{os.getpid()}"
	tmp_m.write_text(json.dumps(new_manifest, indent="\t") + "\n", encoding="utf-8")
	os.replace(tmp_m, app_dir / "app.json")

	if prev_slot and prev_slot != target_slot:
		shutil.rmtree(app_dir / prev_slot, ignore_errors=True)
	else:
		keep = {"app.json", "current", target_slot}
		for item in list(app_dir.iterdir()):
			if item.name in keep or item.name.startswith(".upgrade-"):
				continue
			if item.is_dir() and not item.is_symlink():
				shutil.rmtree(item, ignore_errors=True)
			else:
				item.unlink(missing_ok=True)


def binfmt_profiles_path(cache_home):
	return cache_home / "craft64/binfmt-profiles.ini"


def rebuild_binfmt_profiles(cache_home, records, load_manifest_fn, resolve_plan_fn):
	out_path = binfmt_profiles_path(cache_home)
	out_path.parent.mkdir(parents=True, exist_ok=True)
	lines = ["# Auto-generated by craft64-app; do not edit by hand."]
	written_sections = set()
	for app_id, rec in sorted(records.items()):
		app_dir = Path(rec["app_dir"])
		manifest = load_manifest_fn(app_dir)
		if not isinstance(manifest, dict):
			continue
		if manifest.get("domain") not in ("linux", "android"):
			continue
		if "launcher" in manifest or "apk" in manifest:
			continue
		entries = []
		if "components" in manifest:
			for ck, cv in sorted(manifest["components"].items()):
				entries.append((ck, cv["exec"]))
		elif "exec" in manifest:
			entries.append((None, manifest["exec"]))
		for comp_key, exec_rel in entries:
			try:
				plan = resolve_plan_fn(app_id, rec, manifest, component=comp_key, user_args=[], probe_cgroup=False)
			except Exception:
				continue
			exec_path = str((app_dir / exec_rel).resolve())
			if exec_path in written_sections:
				continue
			written_sections.add(exec_path)
			lines.append(f"\n[{exec_path}]")
			lines.append(f"id={app_id}")
			argv = plan.get("argv") or []
			desktop_flag = "0" if "--sandbox" in argv else "1"
			lines.append(f"desktop={desktop_flag}")
			if plan.get("rootfs") and plan["rootfs"] != "auto":
				lines.append(f"rootfs={plan['rootfs']}")
			if manifest.get("cwd"):
				lines.append(f"cwd={plan['cwd']}")
			for u in plan.get("env_unset") or []:
				lines.append(f"unset={u}")
			for k, v in sorted((plan.get("env_set") or {}).items()):
				if k in ("DISPLAY", "XAUTHORITY"):
					continue
				lines.append(f"env={k}={v}")
			if "--" in argv:
				sep = argv.index("--")
				for a in argv[sep + 2:]:
					lines.append(f"arg={a}")
	tmp = out_path.parent / f".binfmt-profiles.ini.tmp.{os.getpid()}"
	tmp.write_text("\n".join(lines) + "\n", encoding="utf-8")
	os.replace(tmp, out_path)
	return len(written_sections), str(out_path)


def _virgl_use_fork_mode():
	override = os.environ.get("CRAFT64_VIRGL_FORK", "auto").strip().lower()
	if override in ("1", "yes", "true"):
		return True
	if override in ("0", "no", "false"):
		return False
	for base in (Path("/usr/lib"), Path("/usr/lib/riscv64-linux-gnu"), Path("/usr/lib/x86_64-linux-gnu")):
		cand = base / "libvirglrenderer.so.1"
		if cand.is_symlink():
			m = re.match(r"^libvirglrenderer\.so\.1\.([0-9]+)\.", cand.resolve().name)
			if m:
				return int(m.group(1)) < 9
	return False


def ensure_virgl_server():
	explicit = os.environ.get("CRAFT64_GPU_MODE", "").strip()
	if explicit and explicit != "virgl":
		return False
	sock = Path(os.environ.get("CRAFT64_VIRGL_SOCKET") or "/tmp/.virgl_test")
	if sock.exists():
		return True
	node = os.environ.get("CRAFT64_VIRGL_RENDERNODE") or "/dev/dri/renderD128"
	srv = shutil.which("virgl_test_server")
	if not srv or not os.access(node, os.R_OK | os.W_OK):
		return False
	args = [srv]
	if not _virgl_use_fork_mode():
		args += ["--no-fork", "--multi-clients"]
	args += ["--use-egl-surfaceless", "--rendernode", node, "--socket-path", str(sock), "--use-gles"]
	log_path = Path(os.environ.get("XDG_RUNTIME_DIR") or "/tmp") / "craft64-virgl-server.log"
	try:
		with open(log_path, "ab") as lf:
			subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=lf, stderr=lf, start_new_session=True)
	except OSError:
		return False
	for _ in range(15):
		if sock.exists():
			return True
		time.sleep(0.05)
	return sock.exists()


def _desktop_quote(arg):
	needs = any(c in arg for c in ' \t\n"\'\\><~|&;$*?#()`')
	if not needs:
		return arg
	escaped = arg.replace("\\", "\\\\").replace('"', '\\"').replace("$", "\\$").replace("`", "\\`")
	return f'"{escaped}"'


def _sanitize_shortcut_name(name):
	cleaned = "".join(c if c.isalnum() or c in "-_." else "-" for c in name.strip())
	cleaned = "-".join(part for part in cleaned.split("-") if part)
	if not cleaned:
		cleaned = "App"
	if not cleaned.endswith(".desktop"):
		cleaned += ".desktop"
	return cleaned


def trust_desktop_files(paths):
	existing = [str(p) for p in paths if Path(p).is_file()]
	if not existing:
		return
	for p in existing:
		try:
			os.chmod(p, 0o755)
		except OSError:
			pass
	gio = shutil.which("gio")
	if gio:
		env = dict(os.environ)
		if not env.get("DBUS_SESSION_BUS_ADDRESS"):
			sock = f"/run/user/{os.getuid()}/bus"
			if os.path.exists(sock):
				env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={sock}"
		for p in existing:
			subprocess.run([gio, "set", "-t", "string", p, "metadata::trust", "true"],
				env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
			subprocess.run([gio, "set", "-t", "string", p, "metadata::trusted", "true"],
				env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
	for p in existing:
		try:
			Path(p).touch(exist_ok=True)
		except OSError:
			pass


def _refresh_desktop_caches(data_home):
	hicolor = data_home / "icons/hicolor"
	apps_dir = data_home / "applications"
	gtk_cache = shutil.which("gtk-update-icon-cache")
	if gtk_cache and hicolor.is_dir():
		subprocess.run([gtk_cache, "-f", "-t", str(hicolor)],
			stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
	update_db = shutil.which("update-desktop-database")
	if update_db and apps_dir.is_dir():
		subprocess.run([update_db, str(apps_dir)],
			stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)


def _install_icon(app_id, icon_src, data_home):
	managed = []
	if not icon_src:
		return "", managed
	src = Path(icon_src)
	if not src.is_file():
		return "", managed
	suffix = src.suffix.lower()
	if suffix == ".svg":
		targets = [data_home / "icons/hicolor/scalable/apps" / f"craft64-{app_id}.svg"]
	else:
		ext = suffix if suffix in (".png", ".xpm") else ".png"
		targets = [
			data_home / "icons/hicolor/256x256/apps" / f"craft64-{app_id}{ext}",
			data_home / "icons/hicolor/128x128/apps" / f"craft64-{app_id}{ext}",
		]
	primary = ""
	for dst in targets:
		dst.parent.mkdir(parents=True, exist_ok=True)
		shutil.copy2(src, dst)
		os.chmod(dst, 0o644)
		managed.append(str(dst))
		if not primary:
			primary = str(dst)
	return primary, managed


def _format_exec_prefix(exec_prefix):
	if isinstance(exec_prefix, (list, tuple)):
		return " ".join(_desktop_quote(str(a)) for a in exec_prefix)
	return _desktop_quote(str(exec_prefix))


def _build_desktop_text(manifest, exec_prefix, icon_path):
	app_id = manifest["id"]
	name = manifest["name"]
	ui = manifest.get("ui", "gui")
	wm_class = manifest.get("wm_class")
	categories = manifest.get("categories") or ["Utility"]
	mime_types = manifest.get("mime_types") or []
	components = manifest.get("components") or {}

	quoted_cmd = _format_exec_prefix(exec_prefix)
	exec_line = f"{quoted_cmd} run {_desktop_quote(app_id)}"
	if ui != "terminal":
		exec_line += " -- %U"

	actions = []
	action_blocks = []
	for comp_key, comp_cfg in components.items():
		if comp_key == manifest.get("default_component"):
			continue
		act_id = "Comp-" + "".join(c if c.isalnum() or c == "-" else "-" for c in comp_key)
		label = comp_cfg.get("label") or comp_key
		actions.append(act_id)
		action_blocks.append(
			f"\n[Desktop Action {act_id}]\n"
			f"Name={label}\n"
			f"Exec={quoted_cmd} run {_desktop_quote(app_id)} --component {_desktop_quote(comp_key)} -- %U\n"
		)

	actions.extend(["Restart", "Quit"])
	action_blocks.append(
		f"\n[Desktop Action Restart]\n"
		f"Name=Restart {name}\n"
		f"Exec={quoted_cmd} restart {_desktop_quote(app_id)}\n"
	)
	action_blocks.append(
		f"\n[Desktop Action Quit]\n"
		f"Name=Quit {name} Completely\n"
		f"Exec={quoted_cmd} quit {_desktop_quote(app_id)}\n"
	)

	lines = [
		"[Desktop Entry]",
		"Type=Application",
		"Version=1.5",
		f"Name={name}",
		f"Exec={exec_line}",
		f"Terminal={'true' if ui == 'terminal' else 'false'}",
		f"Categories={';'.join(categories)};",
	]
	if icon_path:
		lines.append(f"Icon={icon_path}")
	if wm_class:
		lines.append(f"StartupWMClass={wm_class}")
	if mime_types:
		lines.append(f"MimeType={';'.join(mime_types)};")
	lines.append(f"Actions={';'.join(actions)};")
	return "\n".join(lines) + "\n" + "".join(action_blocks)


def register_desktop(manifest, app_dir, exec_prefix, data_home, create_shortcut=True):
	if manifest.get("ui", "gui") == "cli":
		return []
	data_home = Path(data_home)
	managed = []

	icon_rel = manifest.get("icon")
	icon_src = str((Path(app_dir) / icon_rel).resolve()) if icon_rel else ""
	icon_path, icon_files = _install_icon(manifest["id"], icon_src, data_home)
	managed.extend(icon_files)

	desktop_name = manifest.get("desktop_file") or f"craft64-{manifest['id']}.desktop"
	if not desktop_name.endswith(".desktop"):
		desktop_name += ".desktop"
	apps_dir = data_home / "applications"
	apps_dir.mkdir(parents=True, exist_ok=True)
	desktop_path = apps_dir / desktop_name
	desktop_path.write_text(_build_desktop_text(manifest, exec_prefix, icon_path), encoding="utf-8")
	os.chmod(desktop_path, 0o755)
	managed.append(str(desktop_path))

	desktop_dir = Path.home() / "Desktop"
	if create_shortcut and desktop_dir.is_dir():
		shortcut_name = manifest.get("shortcut") or _sanitize_shortcut_name(manifest["name"])
		if not shortcut_name.endswith(".desktop"):
			shortcut_name += ".desktop"
		shortcut_path = desktop_dir / shortcut_name
		shutil.copy2(desktop_path, shortcut_path)
		trust_desktop_files([shortcut_path])
		managed.append(str(shortcut_path))

	_refresh_desktop_caches(data_home)
	return managed


def unregister_files(files, data_home):
	removed = []
	for raw in files:
		p = Path(raw)
		if p.is_file() or p.is_symlink():
			try:
				p.unlink()
				removed.append(str(p))
			except OSError:
				pass
	_refresh_desktop_caches(Path(data_home))
	return removed


def register_apk_mime_handler(exec_prefix, data_home):
	data_home = Path(data_home)
	apps_dir = data_home / "applications"
	apps_dir.mkdir(parents=True, exist_ok=True)
	handler = apps_dir / "craft64-apk-handler.desktop"
	text = (
		"[Desktop Entry]\n"
		"Type=Application\n"
		"Version=1.5\n"
		"Name=CRaft64 Android APK Installer\n"
		f"Exec={_format_exec_prefix(exec_prefix)} install %f\n"
		"MimeType=application/vnd.android.package-archive;\n"
		"NoDisplay=true\n"
		"Terminal=false\n"
	)
	handler.write_text(text, encoding="utf-8")
	os.chmod(handler, 0o755)
	_refresh_desktop_caches(data_home)
	xdg_mime = shutil.which("xdg-mime")
	if xdg_mime:
		subprocess.run(
			[xdg_mime, "default", "craft64-apk-handler.desktop", "application/vnd.android.package-archive"],
			stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
		)
	return str(handler)
