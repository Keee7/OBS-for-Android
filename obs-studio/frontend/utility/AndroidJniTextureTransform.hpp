/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <QJniEnvironment>
#include <QJniObject>

class AndroidJniTextureTransform {
	QJniObject array;

public:
	// Only the source's graphics thread calls update(). The global reference
	// is owned by this handle and can be released on any attached thread.
	int update(const QJniObject &host, float matrix[16])
	{
		QJniEnvironment env;
		if (!array.isValid()) {
			jfloatArray local = env->NewFloatArray(16);
			if (!local) {
				env.checkAndClearExceptions();
				return -1;
			}
			array = QJniObject::fromLocalRef(local);
			if (!array.isValid()) {
				env.checkAndClearExceptions();
				return -1;
			}
		}

		jfloatArray values = array.object<jfloatArray>();
		const jint result = host.callMethod<jint>("update", "([F)I", values);
		if (result == 1)
			env->GetFloatArrayRegion(values, 0, 16, matrix);
		return result;
	}
};
