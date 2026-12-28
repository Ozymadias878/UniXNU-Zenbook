#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the A14's Wi-Fi module: Linux 7.0.14's ath11k, mac80211 and cfg80211 on the kernel layer of UniXNU/Ath12kWifi.

A14_WIFI_MODULE names a checkout of https://github.com/UniXNU/Ath12kWifi at MODULE_COMMIT whose deps/ holds its pinned sources
(tools/fetch-sources.sh there). Its generated trees are made here on the first run. Prints one line "OBJ <path>" per object."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

MODULE_COMMIT = 'aa9a1b024ffb5ca782fda6a4f43c23e32f5383af'
HERE = Path(__file__).resolve().parents[1] / 'package/a14-wifi/module'
# The names the board code and wpa_supplicant's socket use. Every other global gets a prefix: sock_release and its like exist in xnu too.
BOARD_NAMES = re.compile(r'_nw_(wifi_\w+|awdl_diag_rxcfg)$')


def fail(text):
    raise SystemExit('build-a14-wifi: ' + text)


def edit(path, pairs, tail=''):
    text = path.read_text()
    for old, new in pairs:
        if text.count(old) != 1:
            fail(f'{path.name}: {text.count(old)} matches for {old[:60]!r}')
        text = text.replace(old, new)
    path.write_text(text + tail)


def prepare(module):
    """The generated trees: the module's own (without ath12k's patches, which this chip does not use) and ath11k's."""
    if not (module / 'out/source-identity.json').is_file() or not (module / 'out/mac80211/main.c').is_file():
        script = (module / 'tools/prepare.sh').read_text()
        for line in ('cd "$(dirname "$0")/.."\n', 'python3 tools/apply-ath12k-patches.py\n'):
            if script.count(line) != 1:
                fail('tools/prepare.sh changed')
            script = script.replace(line, '')
        subprocess.run(['bash', '-c', script], cwd=module, check=True, stdout=subprocess.DEVNULL)
    source = module / 'deps/linux/drivers/net/wireless/ath'
    if not (source / 'ath11k/core.c').is_file():
        fail(f'{source}/ath11k is missing')
    shutil.copy(source / 'spectral_common.h', module / 'out/spectral_common.h')
    tree = module / 'out/ath11k-src'
    shutil.rmtree(tree, ignore_errors=True)
    tree.mkdir()
    traces = set()
    for path in sorted((source / 'ath11k').glob('*.[ch]')):
        shutil.copy(path, tree / path.name)
        traces.update(re.findall(r'trace_ath11k_[a-z_0-9]+', path.read_text()))
    (tree / 'trace.h').write_text('#ifndef LX_ATH11K_TRACE_H\n#define LX_ATH11K_TRACE_H\n' + ''.join(
        f'#define {name}() 0\n' if name.endswith('_enabled') else f'#define {name}(...) ((void)0)\n' for name in sorted(traces)) + '#endif\n')
    # The condition of these waits sends the command: it is evaluated once per round and never again after it succeeded.
    wmi = (tree / 'wmi.c').read_text()
    start = wmi.index('\nint ath11k_wmi_cmd_send(')
    end = wmi.index('\n}\n', start)
    if not wmi.count('wait_event_timeout(', start, end):
        fail('wmi.c: the wait of ath11k_wmi_cmd_send')
    (tree / 'wmi.c').write_text(wmi[:start] + wmi[start:end].replace('wait_event_timeout(', 'wait_event_timeout_once(') + wmi[end:])
    # macOS's en0 is there before the chip runs, with an address made from the board's id. macOS writes that address into every frame, so
    # the chip has to use it too: a router answers nothing that comes from an address other than the one that joined.
    edit(tree / 'mac.c', [('\t\t\tar->mac_addr[4] += i;\n\t\t}\n',
                           '\t\t\tar->mac_addr[4] += i;\n\t\t}\n'
                           '\t\tnw_board_mac(ar->mac_addr);\n')],
         '\nvoid nw_ath11k_sta_statistics(struct ieee80211_hw *hw, struct ieee80211_sta *sta, struct station_info *info)\n'
         '{\n\tath11k_mac_op_sta_statistics(hw, NULL, sta, info);\n}\n')
    # Buffers taken from a receive ring go back to the chip even when none of them completed a frame. Skipping that loses them for good.
    edit(tree / 'dp_rx.c', [('\tif (unlikely(!total_msdu_reaped))\n\t\tgoto exit;\n\n\tfor (i = 0; i < ab->num_radios; i++) {\n',
                             '\tfor (i = 0; i < ab->num_radios; i++) {\n'),
                            ('exit:\n\treturn total_msdu_reaped;\n', '\treturn total_msdu_reaped;\n'),
                            ('\trxcb->is_mcbc = fill_crypto_hdr;\n',
                             '\trxcb->is_mcbc = fill_crypto_hdr;\n\tnw_a14_traffic.rx[!rxcb->is_mcbc]++;\n')])
    # How the chip says each data frame ended, for the traffic report.
    edit(tree / 'dp_tx.c', [('\tskb_cb = ATH11K_SKB_CB(msdu);\n\n\tdma_unmap_single(ab->dev, skb_cb->paddr, msdu->len, DMA_TO_DEVICE);\n\n'
                             '\tif (unlikely(!rcu_access_pointer(ab->pdevs_active[ar->pdev_idx]))) {\n',
                             '\tskb_cb = ATH11K_SKB_CB(msdu);\n\tnw_a14_traffic.tx[min_t(unsigned int, ts->status, 7)]++;\n\n'
                             '\tdma_unmap_single(ab->dev, skb_cb->paddr, msdu->len, DMA_TO_DEVICE);\n\n'
                             '\tif (unlikely(!rcu_access_pointer(ab->pdevs_active[ar->pdev_idx]))) {\n')])
    # Linux takes the name of the laptop's radio settings in board-2.bin from the device tree. This driver runs on one laptop.
    edit(tree / 'core.c', [('\tstruct device_node *node;\n\n\tnode = ab->dev->of_node;\n\tif (!node)\n\t\treturn -ENOENT;\n\n'
                            '\tof_property_read_string(node, "qcom,calibration-variant",\n\t\t\t\t&variant);\n\tif (!variant)\n'
                            '\t\tof_property_read_string(node, "qcom,ath11k-calibration-variant",\n\t\t\t\t\t&variant);\n'
                            '\tif (!variant)\n\t\treturn -ENODATA;\n', '\n\tvariant = "UX3407Q";\n')])
    # Linux waits here up to 20 seconds, on a thread of its own, for the search that tells the country. In this port one thread runs
    # everything, so that search, and the join that asks for it, would have to wait for the wait: look again later instead.
    edit(tree / 'core.h', [('\tstruct work_struct channel_update_work;\n',
                            '\tstruct delayed_work channel_update_work;\n\tunsigned long channel_update_until;\n')])
    edit(tree / 'core.c', [('cancel_work_sync(&ar->channel_update_work);', 'cancel_delayed_work_sync(&ar->channel_update_work);')])
    mac = (tree / 'mac.c').read_text()
    if mac.count('cancel_work_sync(&ar->channel_update_work);') != 2:
        fail('mac.c: the ends of channel_update_work')
    (tree / 'mac.c').write_text(mac.replace('cancel_work_sync(&ar->channel_update_work);',
                                            'ar->channel_update_until = 0;\n\tcancel_delayed_work_sync(&ar->channel_update_work);'))
    # Every join starts the interface again. The country is asked for once: the search for it takes the radio for four seconds.
    edit(tree / 'mac.c', [('INIT_WORK(&ar->channel_update_work, ', 'INIT_DELAYED_WORK(&ar->channel_update_work, '),
                          ('\tif (ar->regdom_set_by_user)\n\t\tgoto fin;\n', '\tif (ar->regdom_set_by_user || ar->ab->new_alpha2[0])\n\t\tgoto fin;\n'),
                          ('\t\tif (test_bit(WMI_TLV_SERVICE_11D_OFFLOAD, ab->wmi_ab.svc_map)) {\n\t\t\treinit_completion(',
                           '\t\tif (!ab->new_alpha2[0] && test_bit(WMI_TLV_SERVICE_11D_OFFLOAD, ab->wmi_ab.svc_map)) {\n\t\t\treinit_completion(')])
    reg = (tree / 'reg.c').read_text()
    start = reg.index('\t\tif (ar->state_11d != ATH11K_11D_IDLE) {\n\t\t\tleft = wait_for_completion_timeout(')
    end = reg.index('\t\tath11k_wmi_send_scan_chan_list_cmd(ar, params);\n\t\tlist_del(&params->list);', start)
    (tree / 'reg.c').write_text(reg[:start] + reg[end:])
    edit(tree / 'reg.c', [
        ('queue_work(ar->ab->workqueue, &ar->channel_update_work);', 'queue_delayed_work(ar->ab->workqueue, &ar->channel_update_work, 0);'),
        ('\t\t\t\t\t channel_update_work);\n', '\t\t\t\t\t channel_update_work.work);\n'),
        ('\tstruct list_head local_update_list;\n\tint left;\n\n\tINIT_LIST_HEAD(&local_update_list);\n',
         '\tstruct list_head local_update_list;\n\n'
         '\tif (ar->state_11d != ATH11K_11D_IDLE || ar->scan.state == ATH11K_SCAN_STARTING ||\n'
         '\t    ar->scan.state == ATH11K_SCAN_RUNNING) {\n'
         '\t\tif (!ar->channel_update_until)\n'
         '\t\t\tar->channel_update_until = (jiffies + ATH11K_SCAN_TIMEOUT_HZ) | 1;\n'
         '\t\tif (time_before(jiffies, ar->channel_update_until)) {\n'
         '\t\t\tqueue_delayed_work(ar->ab->workqueue, &ar->channel_update_work, HZ / 5);\n'
         '\t\t\treturn;\n\t\t}\n'
         '\t\tath11k_dbg(ar->ab, ATH11K_DBG_REG, "channel list sent without the end of the search: country %d search %d\\n",\n'
         '\t\t\t   ar->state_11d, ar->scan.state);\n'
         '\t\tar->state_11d = ATH11K_11D_IDLE;\n\t}\n'
         '\tar->channel_update_until = 0;\n\n'
         '\tINIT_LIST_HEAD(&local_update_list);\n')])
    # A restart after the firmware crashed. Linux tells mac80211 first and lets its thread and the reset wait for each other. One thread runs
    # everything here and starts no such work while a mutex is held, so both waits ran out, the restart failed, and the queues that carry
    # the frames of a join stayed stopped for good. Tell mac80211 once the new firmware runs, and let every start open the queues.
    core = (tree / 'core.c').read_text()
    start = core.index('\treinit_completion(&ab->reconfigure_complete);\n\tath11k_core_post_reconfigure_recovery(ab);\n')
    end = core.index('\tath11k_hif_irq_disable(ab);\n\tath11k_hif_ce_irq_disable(ab);\n\n\tath11k_hif_power_down(ab, false);\n', start)
    (tree / 'core.c').write_text(core[:start] + '\tath11k_core_post_reconfigure_recovery(ab);\n\n' + core[end:])
    edit(tree / 'core.c', [
        ('\tab->is_reset = true;\n',
         '\tab->is_reset = true;\n\treinit_completion(&ab->reconfigure_complete);\n'
         '\tset_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags);\n\tset_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags);\n'),
        ('\t\t\tieee80211_restart_hw(ar->hw);\n', '\t\t\tif (!ab->is_reset)\n\t\t\t\tieee80211_restart_hw(ar->hw);\n'),
        ('\tif (ab->is_reset)\n\t\tcomplete_all(&ab->reconfigure_complete);\n',
         '\tif (ab->is_reset) {\n\t\tcomplete_all(&ab->reconfigure_complete);\n'
         '\t\tfor (int i = 0; i < ab->num_radios; i++) {\n\t\t\tstruct ath11k *ar = ab->pdevs[i].ar;\n\n'
         '\t\t\tif (ar && ar->state == ATH11K_STATE_RESTARTING)\n\t\t\t\tieee80211_restart_hw(ar->hw);\n\t\t}\n\t}\n')],
        '\n/* From the crash of the firmware until the new one is set up. */\nbool nw_ath11k_resetting(struct ieee80211_hw *hw)\n'
        '{\n\tstruct ath11k_base *ab = ((struct ath11k *)hw->priv)->ab;\n\n'
        '\treturn test_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags) ||\n\t       (ab->is_reset && !completion_done(&ab->reconfigure_complete));\n}\n'
        '\n/* The firmware is dead: whatever waits for it ends now. The reset cannot start before that, because it waits for the mutexes. */\n'
        'void nw_ath11k_crashed(struct ath11k_base *ab)\n{\n\tif (!test_bit(ATH11K_FLAG_REGISTERED, &ab->dev_flags))\n\t\treturn;\n'
        '\tset_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags);\n\tset_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags);\n'
        '\tfor (int i = 0; i < ab->num_radios; i++) {\n\t\tstruct ath11k *ar = ab->pdevs[i].ar;\n\n\t\tif (!ar)\n\t\t\tcontinue;\n'
        '\t\tcomplete(&ar->peer_delete_done);\n\t\tcomplete(&ar->install_key_done);\n'
        '\t\tcomplete(&ar->vdev_setup_done);\n\t\tcomplete(&ar->vdev_delete_done);\n\t}\n}\n')
    edit(tree / 'mhi.c', [('\t\tath11k_warn(ab, "firmware crashed: MHI_CB_EE_RDDM\\n");\n',
                           '\t\tath11k_warn(ab, "firmware crashed: MHI_CB_EE_RDDM\\n");\n\t\tnw_ath11k_crashed(ab);\n')])
    edit(tree / 'wmi.c', [('\tint ret = -EOPNOTSUPP;\n\tstruct ath11k_base *ab = wmi_ab->ab;\n\n\tmight_sleep();\n',
                           '\tint ret = -EOPNOTSUPP;\n\tstruct ath11k_base *ab = wmi_ab->ab;\n\n'
                           '\tif (test_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags))\n\t\treturn -ESHUTDOWN;\n\tmight_sleep();\n')])
    # Leaving a network waits until its last frames are sent. The work that sends them does not start by itself here while the caller
    # holds its mutexes, so every leave took the full 5 seconds and the farewell went out after them. Run that work first.
    edit(tree / 'mac.c', [('\tif (drop)\n\t\treturn;\n\n\tath11k_mac_flush_tx_complete(ar);\n',
                           '\tif (drop)\n\t\treturn;\n\n\tflush_work(&ar->wmi_mgmt_tx_work);\n\tath11k_mac_flush_tx_complete(ar);\n'),
                          ('(atomic_read(&ar->dp.num_tx_pending) == 0),',
                           '(atomic_read(&ar->dp.num_tx_pending) == 0 || test_bit(ATH11K_FLAG_CRASH_FLUSH, &ar->ab->dev_flags)),'),
                          ('(atomic_read(&ar->num_pending_mgmt_tx) == 0),',
                           '(atomic_read(&ar->num_pending_mgmt_tx) == 0 || test_bit(ATH11K_FLAG_CRASH_FLUSH, &ar->ab->dev_flags)),')])
    edit(tree / 'mac.c', [('\tmutex_unlock(&ar->conf_mutex);\n\n\trcu_assign_pointer(ab->pdevs_active[ar->pdev_idx],\n\t\t\t   &ab->pdevs[ar->pdev_idx]);\n\n\treturn 0;\n',
                           '\tif (ar->state == ATH11K_STATE_ON) {\n\t\tif (ab->is_reset) {\n\t\t\tab->is_reset = false;\n'
                           '\t\t\tatomic_dec(&ab->reset_count);\n\t\t\tatomic_set(&ab->fail_cont_count, 0);\n\t\t\tcomplete(&ab->reset_complete);\n\t\t}\n'
                           '\t\tieee80211_wake_queues(ar->hw);\n\t}\n'
                           '\tmutex_unlock(&ar->conf_mutex);\n\n\trcu_assign_pointer(ab->pdevs_active[ar->pdev_idx],\n\t\t\t   &ab->pdevs[ar->pdev_idx]);\n\n\treturn 0;\n')])
    # The chip's start, with a report of what it says and with the image written out of the caches (nw_wifi11.c).
    edit(tree / 'mhi.c', [('\tret = mhi_sync_power_up(ab_pci->mhi_ctrl);\n', '\tret = nw_mhi_start(ab_pci->mhi_ctrl);\n'),
                          ('mhi_ctrl->write_reg = ath11k_mhi_op_write_reg;', 'mhi_ctrl->write_reg = nw_mhi_write_reg;')])
    edit(tree / 'pci.c', [], '\nint lx_init_ath11k_pci_init(void)\n{\n\treturn ath11k_pci_init();\n}\n')


def constants_to_data(path):
    """Moves strings and constant tables from __TEXT to __DATA_CONST. The native kernel's __TEXT must fit a gap between Apple's drivers
    (kits/XnuPrelink), which has no room for them. The linker keeps such a section as it is, so equal strings are not merged."""
    data = bytearray(path.read_bytes())
    magic, _, _, _, count = struct.unpack_from('<5I', data)
    if magic != 0xfeedfacf:
        fail(f'{path.name}: not a 64-bit Mach-O object')
    at = 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, at)
        if command == 0x19:
            for i in range(struct.unpack_from('<I', data, at + 64)[0]):
                section = at + 72 + 80 * i
                name, segment = (bytes(data[section + 16 * k:section + 16 * k + 16]).rstrip(b'\0') for k in (0, 1))
                if segment != b'__TEXT' or name not in (b'__cstring', b'__const', b'__ustring'):
                    continue
                new = b'__const' if name == b'__const' else b'__wifi_strings'
                struct.pack_into('<16s16s', data, section, new, b'__DATA_CONST')
                struct.pack_into('<I', data, section + 64, 0)
        at += size
    path.write_bytes(data)


def main():
    if len(sys.argv) != 4:
        fail('usage: build-a14-wifi.py MODULE OUT TARGET-TRIPLE')
    module, out, triple = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), sys.argv[3]
    commit = subprocess.run(['git', '-C', str(module), 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
    if commit != MODULE_COMMIT:
        fail(f'{module} is at {commit or "no commit"}, not {MODULE_COMMIT}')
    out.mkdir(parents=True, exist_ok=True)
    prepare(module)
    output = lambda *command: subprocess.run(command, check=True, capture_output=True, text=True).stdout.strip()
    clang = output('xcrun', '-f', 'clang')
    llvm = Path(output('brew', '--prefix', 'llvm')) / 'bin'
    objcopy = llvm / 'llvm-objcopy'
    nm = llvm / 'llvm-nm' if (llvm / 'llvm-nm').exists() else output('xcrun', '-f', 'llvm-nm')
    resource = subprocess.run([clang, '-print-resource-dir'], check=True, capture_output=True, text=True).stdout.strip() + '/include'
    generated = module / 'out'
    flags = ['-target', triple, '-mkernel', '-fptrauth-function-pointer-type-discrimination', '-Os', '-g0', '-ffreestanding', '-fno-builtin',
             '-fno-common', '-fno-strict-aliasing', '-fwrapv', '-fno-stack-protector', '-fno-delete-null-pointer-checks', '-mgeneral-regs-only',
             '-momit-leaf-frame-pointer', '-std=gnu11', '-w', '-Werror=implicit-function-declaration', '-Wno-error=incompatible-pointer-types',
             f'-fmacro-prefix-map={module}=wifi', f'-fmacro-prefix-map={HERE}=a14-wifi',
             '-DCONFIG_ATH11K_DEBUG', '-DCONFIG_CFG80211=1', '-DCONFIG_MAC80211=1', '-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0',
             '-DCONFIG_MAC80211_RC_DEFAULT=""', '-nostdinc', '-isystem', str(module / 'shim/libc'), '-isystem', resource,
             '-include', str(HERE / 'lx11.h'), '-I', str(HERE), '-I', str(module / 'shim/include'), '-I', str(module / 'include'),
             '-I', str(generated / 'pinned'), '-I', str(module / 'src'), '-I', str(generated)]
    folders = {'ath11k': generated / 'ath11k-src', 'mhi': generated / 'mhi-src', 'qmi': generated / 'os-src', 'mac80211': generated / 'mac80211',
               'cfg80211': generated / 'cfg80211', 'crypto': generated / 'crypto', 'generated': generated, 'a14': HERE, '': module}
    include = {name: ['-I', str(folders[name])] for name in ('ath11k', 'mhi', 'qmi', 'mac80211', 'cfg80211')}
    include['crypto'] = ['-I', str(module / 'shim/crypto'), '-I', str(generated / 'crypto')]
    include['generated'], include['a14'] = include['cfg80211'], include['ath11k']
    jobs = []
    for line in (HERE / 'sources.txt').read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        tree, _, name = line.rpartition(':')
        extra = include.get(tree, include['ath11k'] if name.startswith('src/') else [])
        if name.startswith('src/nw_cfg80211_'):
            extra = include['cfg80211']
        elif name == 'src/nw_fils.c':
            extra = include['mac80211']
        elif name == 'src/nw_crypto_mac80211.c':
            extra = include['crypto'] + include['mac80211']
        elif line == 'crypto:aes-siv.c':
            extra = extra + ['-Daes_siv_encrypt=nw_aes_siv_encrypt', '-Daes_siv_decrypt=nw_aes_siv_decrypt']
        jobs.append((folders[tree] / name, out / f'{tree}{"_" if tree else ""}{Path(name).stem}.o', extra))

    def build(job):
        source, target, extra = job
        result = subprocess.run([clang, '-c', *extra, *flags, str(source), '-o', str(target)], capture_output=True, text=True)
        if result.returncode:
            fail(f'{source}\n{result.stderr}')
        constants_to_data(target)
        names = subprocess.run([nm, '-g', '--defined-only', str(target)], check=True, capture_output=True, text=True).stdout
        return [parts[2] for parts in map(str.split, names.splitlines()) if len(parts) == 3]

    with ThreadPoolExecutor(os.cpu_count()) as pool:
        names = sorted({name for found in pool.map(build, jobs) for name in found if not BOARD_NAMES.match(name)})
        mapping = out / 'rename.txt'
        mapping.write_text(''.join(f'{name} _nwk{name}\n' for name in names))
        list(pool.map(lambda job: subprocess.run([objcopy, f'--redefine-syms={mapping}', str(job[1])], check=True), jobs))
    for _, target, _ in jobs:
        print(f'OBJ {target}')


if __name__ == '__main__':
    main()
