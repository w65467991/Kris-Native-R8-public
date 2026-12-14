"""Show a live RayNeo display and send crown inputs from the Windows desktop."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import tkinter as tk
from tkinter import ttk


ROOT = Path(__file__).resolve().parents[1]
WSL = ['wsl.exe', '--distribution', 'Ubuntu', '--exec']
CROWN_CLICK = 'gpio0 Pulse 1 false 120'


class Monitor:
    def __init__(self, window, ap_image=None, virtual_phone=False):
        self.window = window
        self.ap_image = ap_image
        self.virtual_phone = virtual_phone
        self.long_press = 'gpio0 Pulse 1 false 1000' if ap_image else 'gpio0 Pulse 1 false 5500'
        self.process = None
        self.image = None
        self.last_frame = None
        self.closing = False
        runs = ROOT / '.local/runs'
        runs.mkdir(parents=True, exist_ok=True)
        prefix = 'windows-monitor-nuttx-' if ap_image else 'windows-monitor-'
        self.run = Path(tempfile.mkdtemp(prefix=prefix, dir=runs))
        self.machine = self.run / 'machine'

        name = '独立 NuttX AP' if ap_image else 'T10715-CROWN2'
        if virtual_phone:
            name += ' + 虚拟手机'
        window.title(f'RayNeo iO · {name} 实时监视')
        window.configure(bg='#171c1b')
        frame_width = 1080 if window.winfo_screenwidth() >= 1150 else 540
        self.scale = 1080 // frame_width
        window.geometry(f'{frame_width + 32}x{280 // self.scale + 120}')
        self.status = tk.StringVar(value='正在启动独立 AP…' if ap_image and not virtual_phone else '正在启动固件与虚拟手机…')
        ttk.Label(window, textvariable=self.status).pack(fill='x', padx=16, pady=(12, 8))
        self.screen = tk.Label(window, text='等待固件画面', bg='black', fg='#aebbb7', borderwidth=0)
        self.screen.pack(fill='both', expand=True, padx=16)
        controls = ttk.Frame(window)
        controls.pack(fill='x', padx=16, pady=12)
        for label, action in (
            ('短按 · 空格', lambda: self.send(CROWN_CLICK)),
            ('长按 · L' if ap_image else '长按 5.5 秒 · L', lambda: self.send(self.long_press)),
            ('向上 · ↑', lambda: self.send('i2c0.ots Rotate -400')),
            ('向下 · ↓', lambda: self.send('i2c0.ots Rotate 400')),
            ('打开日志', lambda: os.startfile(self.run)),
        ):
            ttk.Button(controls, text=label, command=action).pack(side='left', padx=(0, 8), ipady=6)
        window.bind('<space>', lambda event: self.key(CROWN_CLICK))
        window.bind('<KeyRelease-l>', lambda event: self.key(self.long_press))
        window.bind('<KeyRelease-L>', lambda event: self.key(self.long_press))
        window.bind('<Up>', lambda event: self.key('i2c0.ots Rotate -400'))
        window.bind('<Down>', lambda event: self.key('i2c0.ots Rotate 400'))
        self.screen.bind('<MouseWheel>', lambda event: self.key(f'i2c0.ots Rotate {400 if event.delta < 0 else -400}'))
        window.protocol('WM_DELETE_WINDOW', self.close)
        window.after(0, self.start)

    def wsl_command(self):
        def wsl_path(path):
            return subprocess.check_output(WSL + ['wslpath', '-a', str(path)], text=True,
                                           encoding='utf-8', creationflags=subprocess.CREATE_NO_WINDOW).strip()

        linux = wsl_path(ROOT)
        local = linux + '/.local'
        phone = local + '/companion-wsl/bin/python'
        renode = local + '/tools/renode-1.17.1-linux/renode_1.17.1-portable/renode'
        image = wsl_path(self.ap_image) if self.virtual_phone else local + '/T10715-CROWN2'
        options = ['--lab-ble', '--lab-native'] if self.virtual_phone else ['--resources', '--fonts', local + '/fonts']
        return WSL + ['env', f'RENODE={renode}', 'TMPDIR=/dev/shm', phone, '-B',
                      linux + '/scripts/boot-ap.py', image,
                      '--output', local + '/runs/' + self.run.name + '/machine',
                      *options, '--phone-python', phone, '--live']

    def start(self):
        try:
            env = os.environ.copy()
            if self.ap_image and not self.virtual_phone:
                local = ROOT / '.local'
                env['RENODE'] = str(local / 'tools/renode-1.17.1-windows/renode_1.17.1-portable/renode.exe')
                env['TEMP'] = env['TMP'] = str(local / 'tmp')
                python = Path(sys.executable).with_name('python.exe')
                command = [str(python), '-B', str(ROOT / 'scripts/boot-ap.py'), str(self.ap_image),
                           '--output', str(self.machine), '--live']
            else:
                command = self.wsl_command()
            with (self.run / 'launcher.log').open('wb') as log:
                self.process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT,
                                                env=env, creationflags=subprocess.CREATE_NO_WINDOW)
        except (OSError, subprocess.CalledProcessError) as error:
            self.status.set(f'启动失败：{error}')
            return
        self.refresh()

    def refresh(self):
        if self.closing:
            return
        frame = self.machine / 'frame.pgm'
        try:
            stat = frame.stat()
            signature = (stat.st_mtime_ns, stat.st_size)
            if signature != self.last_frame:
                image = tk.PhotoImage(data=frame.read_bytes(), format='PPM')
                self.image = image.subsample(self.scale) if self.scale > 1 else image
                self.screen.configure(image=self.image, text='')
                self.status.set(f'实时画面 · 双眼 {image.width()} × {image.height()}')
                self.last_frame = signature
        except (OSError, tk.TclError):
            pass
        if self.process.poll() is None:
            self.window.after(25, self.refresh)
        else:
            self.status.set(f'模拟器已停止（{self.process.returncode}），详细信息见日志。')

    def send(self, command):
        if self.process is None or self.process.poll() is not None:
            return
        try:
            self.process.stdin.write((command + '\n').encode('ascii'))
            self.process.stdin.flush()
        except OSError:
            self.status.set('模拟器输入连接已关闭。')

    def key(self, command):
        self.send(command)
        return 'break'

    def close(self):
        if self.closing:
            return
        self.closing = True
        self.send('quit')
        self.window.withdraw()
        deadline = time.monotonic() + 8

        def wait_for_exit():
            if self.process is None or self.process.poll() is not None:
                self.window.destroy()
            elif time.monotonic() >= deadline:
                self.process.terminate()
                self.window.destroy()
            else:
                self.window.after(100, wait_for_exit)

        wait_for_exit()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ap-image', type=Path, help='standalone NuttX sim-image directory')
    parser.add_argument('--virtual-phone', action='store_true', help='connect a Kris AP to the simulated BLE phone')
    args = parser.parse_args()
    if args.virtual_phone and not args.ap_image:
        parser.error('--virtual-phone requires --ap-image for a Kris AP')
    window = tk.Tk()
    monitor = Monitor(window, args.ap_image.resolve() if args.ap_image else None, args.virtual_phone)
    window.attributes('-topmost', True)
    window.after(700, lambda: window.attributes('-topmost', False))
    window.mainloop()
