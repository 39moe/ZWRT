#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Playwright regression for luci-app-zte-sqm.

Environment:
  SQM_URL       LuCI base URL (default http://192.168.1.1)
  ROUTER_USER   LuCI username (default root)
  ROUTER_PASS   LuCI password (required)
  SQM_HEADLESS  "0" to run headed (default headless)

Usage:
  python3 e2e_sqm.py [--mutate] [--alerts-ack] [--drill]

--mutate temporarily changes shaper limits through the setup wizard and rolls
them back through the audit tab (restores original UCI values). Without it the
script is read-only on device configuration. No rule library/content is used.
"""

import argparse
import os
import sys
from playwright.sync_api import sync_playwright

BASE = os.environ.get("SQM_URL", "http://192.168.1.1").rstrip("/")
USER = os.environ.get("ROUTER_USER", "root")
PW = os.environ.get("ROUTER_PASS", "")
HEADLESS = os.environ.get("SQM_HEADLESS", "1") != "0"
PAGE_PATH = "/cgi-bin/luci/admin/network/zte-sqm"


def log(*args):
    print(*args, flush=True)


def login(page):
    page.goto(BASE + "/cgi-bin/luci/", wait_until="load", timeout=20000)
    if page.locator('input[type="password"]').count():
        page.locator('input[name="luci_username"], input#luci_username, input[type="text"]').first.fill(USER)
        page.locator('input[name="luci_password"], input#luci_password, input[type="password"]').first.fill(PW)
        page.locator('button[type="submit"], input[type="submit"]').first.click()
        page.wait_for_load_state("networkidle", timeout=20000)


def wait_modal_closed(page):
    page.wait_for_function(
        "() => { const ms = Array.from(document.querySelectorAll('.zsqm-modal')); "
        "return ms.every(m => { const cs = getComputedStyle(m); "
        "return cs.visibility === 'hidden' || cs.display === 'none'; }); }",
        timeout=15000,
    )


def visible_modal(page):
    page.wait_for_selector(".zsqm-modal:visible", timeout=10000)
    return page.locator(".zsqm-modal:visible").last


def check_overflow(page, widths):
    for w in widths:
        page.set_viewport_size({"width": w, "height": 900})
        page.wait_for_timeout(200)
        ov = page.evaluate("() => ({sw: document.documentElement.scrollWidth, iw: window.innerWidth})")
        assert ov["sw"] <= ov["iw"] + 1, f"horizontal overflow at {w}: {ov}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mutate", action="store_true",
                    help="apply a temporary limit change and restore it via audit rollback")
    ap.add_argument("--alerts-ack", action="store_true",
                    help="acknowledge pending alerts (mutates ack history only)")
    ap.add_argument("--drill", action="store_true",
                    help="capture a local drill snapshot and remove it")
    args = ap.parse_args()
    if not PW:
        log("ROUTER_PASS is required")
        return 2

    errors = []
    with sync_playwright() as p:
        browser = p.chromium.launch(headless=HEADLESS)
        ctx = browser.new_context(viewport={"width": 1440, "height": 900})
        page = ctx.new_page()
        page.on("console", lambda m: errors.append(("console", m.text)) if m.type == "error" else None)
        page.on("pageerror", lambda e: errors.append(("pageerror", str(e))))
        login(page)
        errors.clear()
        page.goto(BASE + PAGE_PATH, wait_until="load", timeout=30000)
        page.wait_for_selector(".zsqm-wrap", timeout=15000)
        page.wait_for_timeout(900)

        # Semantic tabs + keyboard activation.
        tabs = page.locator('.zsqm-tab[role="tab"]')
        assert tabs.count() >= 8, f"expected 8 tabs, got {tabs.count()}"
        audit_tab = page.locator(".zsqm-tab").filter(has_text="变更审计").first
        audit_tab.focus()
        page.keyboard.press("Enter")
        page.wait_for_timeout(700)
        assert audit_tab.get_attribute("aria-selected") == "true"

        # Setup wizard validation + recommendation calculation (cancel without applying).
        page.locator(".zsqm-tab").filter(has_text="流控总览").first.click()
        page.wait_for_timeout(400)
        page.get_by_role("button", name="配置向导", exact=True).click()
        modal = visible_modal(page)
        down = modal.locator('input[aria-label="下行限速（kbit/s）"]')
        up = modal.locator('input[aria-label="上行限速（kbit/s）"]')
        sd = modal.locator('input[aria-label="签约下行带宽（Mbps）"]')
        su = modal.locator('input[aria-label="签约上行带宽（Mbps）"]')
        orig_down, orig_up = down.input_value(), up.input_value()
        down.fill("")
        up.fill("")
        modal.get_by_role("button", name="保存并应用").click()
        page.wait_for_timeout(200)
        assert "限速值无效" in modal.locator(".zsqm-guide-err").inner_text()
        sd.fill("1000")
        su.fill("100")
        modal.get_by_role("button", name="按 94% / 92% 计算并填入").click()
        page.wait_for_timeout(150)
        assert down.input_value() == "940000" and up.input_value() == "92000"
        modal.get_by_role("button", name="Cancel").click()
        wait_modal_closed(page)

        if args.mutate:
            cur_down = int(orig_down or 0)
            cur_up = int(orig_up or 0)
            new_down = (cur_down - 1000) if cur_down > 1000 else (cur_down + 10000)
            new_up = (cur_up - 100) if cur_up > 100 else (cur_up + 1000)
            page.get_by_role("button", name="配置向导", exact=True).click()
            modal = visible_modal(page)
            modal.locator('input[aria-label="下行限速（kbit/s）"]').fill(str(new_down))
            modal.locator('input[aria-label="上行限速（kbit/s）"]').fill(str(new_up))
            modal.get_by_role("button", name="保存并应用").click()
            wait_modal_closed(page)
            page.wait_for_timeout(1500)
            audit_tab.click()
            page.wait_for_timeout(1200)
            row = page.locator(".zsqm-audit-row").filter(has_text="保存并应用").first
            assert row.count() >= 1, "audit entry for wizard apply missing"
            assert str(new_down) in row.inner_text() or str(new_up) in row.inner_text()
            row.get_by_role("button", name="回滚到此前配置").click()
            modal = visible_modal(page)
            modal.get_by_role("button", name="确认回滚").click()
            wait_modal_closed(page)
            page.wait_for_timeout(1500)
            assert "回滚配置" in page.locator(".zsqm-audit-row").first.inner_text()
            vals = page.evaluate("""() => {
                const d = document.getElementById('widget.cbid.sqm-npu.wan.download');
                const u = document.getElementById('widget.cbid.sqm-npu.wan.upload');
                const v = el => el ? (el.value !== undefined ? String(el.value) : '') : '';
                return {down: v(d), up: v(u)};
            }""")
            assert vals["down"] == orig_down and vals["up"] == orig_up, (vals, orig_down, orig_up)

        # Audit tab: alert history section is rendered.
        audit_tab.click()
        page.wait_for_timeout(900)
        assert "告警历史与确认" in page.locator(".zsqm-wrap").inner_text()
        if args.alerts_ack:
            btn = page.get_by_role("button", name="全部确认")
            if btn.count():
                btn.first.click()
                page.wait_for_timeout(1200)
                assert "已确认全部告警" in page.locator(".zsqm-wrap").inner_text()

        if args.drill:
            page.locator(".zsqm-tab").filter(has_text="演习回放").first.click()
            page.wait_for_timeout(600)
            page.get_by_role("button", name="捕获当前快照").click()
            page.wait_for_timeout(800)
            assert "已捕获快照" in page.locator(".zsqm-wrap").inner_text()

        # Overflow checks on audit + overview.
        check_overflow(page, (1280, 1080, 760))
        page.locator(".zsqm-tab").filter(has_text="流控总览").first.click()
        page.wait_for_timeout(400)
        check_overflow(page, (1080, 760))

        # Glossary present and expandable.
        gloss = page.locator("details.zsqm-glossary")
        assert gloss.count() == 1
        gloss.locator("summary").click()
        assert "DWRR" in gloss.inner_text()
        assert len(errors) == 0, errors
        log("E2E PASS (mutate=%s, alerts_ack=%s, drill=%s)" % (args.mutate, args.alerts_ack, args.drill))
        browser.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
