/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "OBSTranslator.hpp"

#include <OBSApp.hpp>

#include <qt-wrappers.hpp>

#include "moc_OBSTranslator.cpp"

#include <cstring>

QString OBSTranslator::translate(const char *context, const char *sourceText, const char *, int) const
{
	if (!sourceText)
		return QString();

	const char *out = nullptr;
	if (context && (std::strcmp(context, "QLineEdit") == 0 || std::strcmp(context, "QWidgetTextControl") == 0)) {
		static constexpr struct {
			const char *qtText;
			const char *obsKey;
		} kTextEditMap[] = {
			{"&Undo", "Undo.Undo"},
			{"&Redo", "Undo.Redo"},
			{"Cu&t", "Cut"},
			{"&Copy", "Copy"},
			{"&Paste", "Paste"},
			{"Delete", "Delete"},
			{"Select All", "SelectAll"},
		};
		for (const auto &entry : kTextEditMap) {
			if (std::strcmp(sourceText, entry.qtText) == 0 && App()->TranslateString(entry.obsKey, &out))
				return QT_UTF8(out);
		}
	}

	QString str(sourceText);
	str.replace(" ", "");
	if (!App()->TranslateString(QT_TO_UTF8(str), &out)) {
		return QString(sourceText);
	}

	return QT_UTF8(out);
}
