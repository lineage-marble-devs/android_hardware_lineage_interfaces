/*
 * SPDX-FileCopyrightText: 2026 zclkkk
 * SPDX-License-Identifier: Apache-2.0
 */

package vendor.lineage.framepolicy;

import vendor.lineage.framepolicy.GameSession;

@VintfStability
oneway interface IFramePolicy {
    void setGameSession(in GameSession session);
    void clearGameSession();
}
