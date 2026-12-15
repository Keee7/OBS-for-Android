#!/usr/bin/env python3
"""Generate the Android settings form with containers attached before building subtrees."""

import re
import subprocess
import sys
import tempfile
from pathlib import Path
from xml.etree import ElementTree


def main(uic, form, output):
    form = Path(form)
    output = Path(output)
    output.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        generated = Path(tmp) / output.name
        subprocess.run([uic, str(form), "-o", str(generated)], check=True)
        source = generated.read_text(encoding="utf-8")

    # uic normally builds each container's child subtree before attaching it.
    # Pre-parent pages where applicable and hoist setWidget/addWidget/addTab
    # to immediately after setObjectName so children are constructed inside
    # their final container without reparenting or eager scroll-area layout.
    for widget in ElementTree.parse(form).iter("widget"):
        container_cls = widget.get("class")
        if container_cls not in ("QScrollArea", "QStackedWidget", "QTabWidget"):
            continue
        container_name = widget.get("name")

        for page in widget.findall("widget"):
            page_cls = page.get("class")
            page_name = page.get("name")
            if not page_cls or not page_name:
                continue

            if container_cls == "QScrollArea":
                parent_expr = f"{container_name}->viewport()"
                insert_pattern = re.compile(
                    rf"^( +{re.escape(container_name)}->setWidget\({re.escape(page_name)}\);)\r?\n",
                    re.MULTILINE,
                )
            elif container_cls == "QStackedWidget":
                parent_expr = container_name
                insert_pattern = re.compile(
                    rf"^( +{re.escape(container_name)}->addWidget\({re.escape(page_name)}\);)\r?\n",
                    re.MULTILINE,
                )
            else:
                parent_expr = None
                insert_pattern = re.compile(
                    rf"^( +{re.escape(container_name)}->addTab\({re.escape(page_name)}, [^\r\n]+\);)\r?\n",
                    re.MULTILINE,
                )

            if parent_expr is not None:
                ctor_pattern = re.compile(
                    rf"^( +{re.escape(page_name)} = new {re.escape(page_cls)}\()\);$",
                    re.MULTILINE,
                )
                source, count = ctor_pattern.subn(
                    lambda match: f"{match[1]}{parent_expr});", source
                )
                if count != 1:
                    raise RuntimeError(
                        f"Unexpected uic constructor for settings widget {page_name} ({page_cls})"
                    )

            matches = list(insert_pattern.finditer(source))
            if len(matches) != 1:
                raise RuntimeError(
                    f"Unexpected uic insertion for settings widget {page_name} in {container_name}"
                )
            insert_stmt = matches[0].group(1).strip()
            source = source[: matches[0].start()] + source[matches[0].end() :]

            anchor_pattern = re.compile(
                rf"^(( +){re.escape(page_name)}->setObjectName\([^\r\n]+\);)$",
                re.MULTILINE,
            )
            source, count = anchor_pattern.subn(
                lambda match: f"{match[1]}\n{match[2]}{insert_stmt}", source
            )
            if count != 1:
                raise RuntimeError(
                    f"Unexpected uic setObjectName for settings widget {page_name}"
                )

    # Avoid QStackedLayout::sizeHint()/minimumSize() scanning and polishing all
    # hidden top-level settings pages when the dialog is first shown.
    stacked_helper = (
        "class OBSAndroidCurrentPageStackedWidget : public QStackedWidget {\n"
        "public:\n"
        "    explicit OBSAndroidCurrentPageStackedWidget(QWidget *parent = nullptr)\n"
        "        : QStackedWidget(parent)\n"
        "    {\n"
        "        setMinimumSize(1, 1);\n"
        "    }\n"
        "\n"
        "    QSize sizeHint() const override\n"
        "    {\n"
        "        if (QWidget *w = currentWidget()) {\n"
        "            return w->sizeHint();\n"
        "        }\n"
        "        return QStackedWidget::sizeHint();\n"
        "    }\n"
        "\n"
        "    QSize minimumSizeHint() const override\n"
        "    {\n"
        "        if (QWidget *w = currentWidget()) {\n"
        "            return w->minimumSizeHint();\n"
        "        }\n"
        "        return QStackedWidget::minimumSizeHint();\n"
        "    }\n"
        "};\n\n"
    )
    qt_begin_pattern = re.compile(r"^QT_BEGIN_NAMESPACE$", re.MULTILINE)
    source, count = qt_begin_pattern.subn(
        lambda match: f"{stacked_helper}{match[0]}", source, count=1
    )
    if count != 1:
        raise RuntimeError("Unexpected uic header: missing QT_BEGIN_NAMESPACE")

    settings_pages_pattern = re.compile(
        r"^( +settingsPages = new )QStackedWidget(\([^\r\n]+\);)$", re.MULTILINE
    )
    source, count = settings_pages_pattern.subn(
        lambda match: f"{match[1]}OBSAndroidCurrentPageStackedWidget{match[2]}", source
    )
    if count != 1:
        raise RuntimeError("Unexpected uic constructor for settingsPages")

    output.write_text(source, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main(*sys.argv[1:])
