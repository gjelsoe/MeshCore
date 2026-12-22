#!/usr/bin/env python3
"""Rebuild docs/MeshCore_OTA_Push_Guide.pdf from docs/ota_push_guide/guide.html.

Needs Playwright for Python (pip install playwright) and Chrome/Chromium
(`playwright install chromium`, or set CHROME=/path/to/chrome).

Usage: python3 docs/ota_push_guide/build_pdf.py
"""
import os
import pathlib
from playwright.sync_api import sync_playwright

HERE = pathlib.Path(__file__).resolve().parent
OUT = HERE.parent / "MeshCore_OTA_Push_Guide.pdf"
FOOTER = ('<div style="width:100%;text-align:center;font-size:7px;color:#444;font-family:Arial,sans-serif">'
          'MeshCore OTA Push · page <span class="pageNumber"></span> of <span class="totalPages"></span></div>')


def main():
    with sync_playwright() as p:
        kw = {"executable_path": os.environ["CHROME"]} if os.environ.get("CHROME") else {}
        browser = p.chromium.launch(**kw)
        page = browser.new_page()
        page.goto((HERE / "guide.html").as_uri())
        page.wait_for_load_state("networkidle")
        page.pdf(path=str(OUT), format="A4", prefer_css_page_size=True, print_background=True,
                 display_header_footer=True, header_template="<span></span>", footer_template=FOOTER)
        browser.close()
    print(f"wrote {OUT}")


if __name__ == "__main__":
    main()
