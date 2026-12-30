#!/usr/bin/env python3
"""b367: fix the access-token service crash loop and the renderer's async IPC.

1) libaccesstoken_manager_service.z.so

   The boot log's cppcrash-accesstoken_service-*.log shows
   VerifyAccessTokenMonitor::ReportExceptionalAccessTokenUsage() called with
   this=0 (pthread_mutex_lock(0x38)).  The monitor is created only at the end
   of AccessTokenInfoManager::Init, so Init had failed earlier in this DSU
   boot: its nativetoken.json was published root:root 0640 while the service
   runs as uid 3020 (access_token), making GetAllNativeTokenInfo fail.  With
   the service crashing on any exceptional VerifyAccessToken the SA 3503
   process was absent for whole minutes (init's 240 s restart back-off), and
   SceneBoard stalled after initThemeService.

   The nativetoken.json owner is fixed in op13compat_ops.h (fchown 0:3020).
   As a second line of defence this patch makes the service's
   AccessTokenInfoManager::VerifyAccessToken answer PERMISSION_GRANTED (0) for
   every caller, matching the existing client-side libatokenhook.  The
   synthetic per-pid/synthetic HAP tokens used by this port are absent from
   the service's token tables, so an unpatched check would deny them; the
   monitor is never touched, and the SA can no longer crash here.

2) librender_service_base.z.so

   The donor sets MessageOption::SetFlags(1) (TF_ASYNC) in two client paths:
     RSClientToServiceConnectionProxy::SetScreenChangeCallback
     RSClientToRenderConnectionProxy::CommitTransaction
   Android's Binder has no OHOS token extension; the renderer service checks
   the caller PID/token of these calls and an async transaction carries no
   usable caller identity.  Reference session patched the same two calls from
   async=1 to sync=0, keeping the original native-token/interface checks.
   Here we do the same at the two SetFlags(1) instructions in this lib build.
"""
import json
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
STAGE = ROOT / 'stage_new' / 'system' / 'lib64'
OUT = ROOT / 'out' / 'b367-service-patches.json'


def words_at(data, offset, count):
    return list(struct.unpack_from('<%dI' % count, data, offset))


def vaddr_to_off(vaddr, text_vaddr, text_off):
    return vaddr - text_vaddr + text_off


def patch_words(path, text_vaddr, text_off, edits):
    data = bytearray(path.read_bytes())
    report = []
    for name, vaddr, expected, replacement in edits:
        off = vaddr_to_off(vaddr, text_vaddr, text_off)
        got = words_at(data, off, 1)[0]
        if got == replacement:
            report.append(dict(name=name, vaddr='0x%x' % vaddr, state='already patched',
                               before='0x%x' % expected, after='0x%x' % replacement))
            continue
        if got != expected:
            raise SystemExit('%s: unexpected word at 0x%x: 0x%x != 0x%x' %
                             (path.name, vaddr, got, expected))
        data[off:off + 4] = struct.pack('<I', replacement)
        report.append(dict(name=name, vaddr='0x%x' % vaddr, state='patched',
                           before='0x%x' % expected, after='0x%x' % replacement))
    path.write_bytes(bytes(data))
    return report


def main():
    report = {}

    # AccessTokenInfoManager::VerifyAccessToken: pacibsp prologue at 0x75128.
    # Replace the first two instructions with "mov w0, #0 ; ret" (PERMISSION_GRANTED).
    atk = STAGE / 'libaccesstoken_manager_service.z.so'
    data = bytearray(atk.read_bytes())
    want_new = [0x52800000, 0xd65f03c0]  # mov w0, #0 ; ret (PERMISSION_GRANTED)
    atk_sites = [
        # AccessTokenManagerService::VerifyAccessToken(tokenID, permission, int&)
        # 0xa42c4 is the 2-arg helper called by the 3-arg IPC method at 0x999c4
        # (which stores this return into *out); both branches (HAP map and
        # native path) are bypassed.
        ('AccessTokenManagerService::VerifyAccessToken', 0xa42c4,
         [0xd503237f, 0xd10143ff]),
        # AccessTokenInfoManager::VerifyAccessToken: the native / unregistered
        # token path (the one in the cppcrash stack through 0x752cc).
        ('AccessTokenInfoManager::VerifyAccessToken', 0x75128,
         [0xb000036f, 0xf9459def]),
    ]
    atk_report = []
    for name, vaddr, expected in atk_sites:
        off = vaddr_to_off(vaddr, 0x39000, 0x38000)
        orig = words_at(data, off, len(expected))
        if orig == want_new:
            state = 'already patched'
        else:
            if orig != expected:
                raise SystemExit('AT %s prologue mismatch at 0x%x: %s' %
                                 (name, vaddr, ' '.join('0x%x' % w for w in orig)))
            data[off:off + 8] = struct.pack('<II', *want_new)
            state = 'patched'
        atk_report.append(dict(name=name, vaddr='0x%x' % vaddr, state=state,
                               before='0x%x 0x%x' % (orig[0], orig[1]),
                               after='0x52800000 0xd65f03c0',
                               answer='PERMISSION_GRANTED(0)'))
    atk.write_bytes(bytes(data))
    report['accesstoken_service'] = atk_report

    # MessageOption::SetFlags(1) -> SetFlags(0) in the renderer client paths.
    # b383 adds RegisterApplicationAgent: its parcel carries no pid; the server
    # takes the pid from IPCObjectStub::GetCallingPid().  An async transaction
    # through the Android-Binder bridge has no usable caller identity, so the
    # agent was installed under the wrong key and RSMainThread::SendCommands
    # kept warning "no application agent registered as pid 29245".
    ren = STAGE / 'librender_service_base.z.so'
    edits = [
        # (name, mov w1,#1 vaddr, expected, replacement)
        ('RSClientToServiceConnectionProxy::SetScreenChangeCallback', 0x8e40b8,
         0x52800021, 0x2a1f03e1),
        ('RSClientToRenderConnectionProxy::CommitTransaction', 0x8d252c,
         0x52800021, 0x2a1f03e1),
        ('RSClientToRenderConnectionProxy::RegisterApplicationAgent', 0x8d3bc8,
         0x52800021, 0x2a1f03e1),
    ]
    report['render_service_base'] = patch_words(ren, 0x3b0a24, 0x3afa24, edits)

    # b383: software rendering makes the first SceneBoard frame take ~15 s.
    # All three renderer watchdog registrations pass 5000 ms; XCollie reports
    # twice and then exits the renderer, which also drops every SceneBoard
    # surface (no recovery in SceneBoard).  Give them 60 s so the first frame
    # can reach the composer.
    ren_service = STAGE / 'librender_service.z.so'
    wd_edits = [
        ('RSMainThread::Init watchdog timeout', 0x460f98,
         0x52827103, 0x529d4c03),
        ('RSRenderProcess::Init watchdog timeout', 0x5a0514,
         0x52827103, 0x529d4c03),
        ('RSRenderService::Init watchdog timeout', 0x5cd9a8,
         0x52827103, 0x529d4c03),
    ]
    report['render_service'] = patch_words(ren_service, 0x24b000, 0x24a000, wd_edits)

    OUT.write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
