<template>
  <!-- 首次进入免责声明：整页替换（非浮层），与 update-dialog.vue 同构 -->
  <div class="dd">
    <div class="dd-card">
      <div class="dd-left">
        <div class="dd-head">
          <text class="dd-title">使用前须知与免责声明</text>
          <text class="dd-badge">首次启动</text>
        </div>
        <text class="dd-sub">请仔细阅读以下条款，同意后方可继续使用本软件</text>
        <scroller class="dd-scroll">
          <template v-for="(item, i) in items">
            <text v-if="item.kind === 'h'" :key="'dh' + i" class="dd-sec">{{ item.text }}</text>
            <text v-else-if="item.kind === 'p'" :key="'dp' + i" class="dd-line">{{ item.text }}</text>
            <div v-else :key="'dg' + i" class="dd-gap"></div>
          </template>
        </scroller>
      </div>
      <div class="dd-right">
        <div class="dd-btn dd-btn-main" @click="onAgree">
          <text class="dd-btn-t-main">{{ busy ? '正在进入…' : '同意并进入' }}</text>
        </div>
        <div class="dd-btn" @click="onDecline">
          <text class="dd-btn-t">不同意并退出</text>
        </div>
        <text class="dd-tip">{{ tip }}</text>
      </div>
    </div>
  </div>
</template>

<script>
import { acceptDisclaimer } from '../services/disclaimer.js';
import { APP_VERSION } from '../services/version.js';

const ITEMS = [
  { kind: 'h', text: '一、开源地址与协议' },
  { kind: 'p', text: '项目仓库：https://github.com/56dz/PenCG' },
  { kind: 'p', text: '开源协议：GNU General Public License v3.0（GPL-3.0）' },
  { kind: 'p', text: '本项目遵循 GPL-3.0 协议开源，欢迎在协议允许范围内学习、审计与二次开发。' },
  { kind: 'g', text: '' },
  { kind: 'h', text: '二、非官方独立声明' },
  { kind: 'p', text: 'PenCG 为第三方个人开源客户端，与网易云游戏（cg.163.com）及网易有道 / 有道词典笔官方均无任何关联、授权或合作关系。' },
  { kind: 'p', text: '软件内展示的所有游戏名称、图标、封面及云游戏服务内容，其版权均归原权利人及网易云游戏平台所有。' },
  { kind: 'g', text: '' },
  { kind: 'h', text: '三、免责条款' },
  { kind: 'p', text: '1. 本软件仅限个人学习交流与技术研究使用，严禁用于任何商业盈利或违法违规用途。' },
  { kind: 'p', text: '2. 本软件按“现状（AS IS）”提供，不对适用性、稳定性或服务可用性作任何明示或暗示的担保。' },
  { kind: 'p', text: '3. 使用过程中可能涉及的账号安全、平台风控、设备异常、网络流量费用及数据损失等风险，均由使用者自行承担。' },
  { kind: 'p', text: '4. 本软件不提供任何游戏资源、付费权益或官方限制的破解服务，所有云游玩均需遵守对应平台规则。' },
  { kind: 'p', text: '5. 点击「同意并进入」即视为您已完整阅读、理解并同意上述全部内容；如不同意，请立即退出并卸载本软件。' }
];

export default {
  data() {
    return {
      items: ITEMS,
      busy: false,
      tip: 'PenCG v' + APP_VERSION + ' · 仅首次启动展示，同意后不再弹出'
    };
  },
  methods: {
    async onAgree() {
      if (this.busy) return;
      this.busy = true;
      try {
        await acceptDisclaimer();
      } finally {
        this.busy = false;
      }
    },
    onDecline() {
      try {
        if (typeof $falcon !== 'undefined' && $falcon) {
          if (typeof $falcon.finish === 'function') {
            $falcon.finish();
            return;
          }
          if (typeof $falcon.exit === 'function') {
            $falcon.exit();
            return;
          }
          if (typeof $falcon.navBack === 'function') {
            $falcon.navBack();
            return;
          }
        }
      } catch (e) {
        /* ignore */
      }
      this.tip = '不同意条款请按设备返回键退出并卸载本软件';
    }
  }
};
</script>

<style lang="less" scoped>
@import "base.less";

.dd {
  width: 100vw;
  height: 100vh;
  flex-direction: row;
  justify-content: center;
  align-items: center;
  background-color: @background-color;
}

.dd-card {
  width: 81.25vw;
  height: 87.2181vh;
  flex-direction: row;
  border-radius: 1.4584vw;
  background-color: @card-background-color;
  border-width: 1px;
  border-style: solid;
  border-color: @card-border-color;
  padding-left: 1.6667vw;
  padding-right: 1.6667vw;
  padding-top: 5.2632vh;
  padding-bottom: 5.2632vh;
}

.dd-left {
  width: 47.9167vw;
  height: 76.6918vh;
  flex-direction: column;
}

.dd-right {
  width: 28.3334vw;
  height: 76.6918vh;
  flex-direction: column;
  justify-content: center;
  margin-left: 1.6667vw;
}

.dd-head {
  width: 47.9167vw;
  height: 7.5188vh;
  flex-direction: row;
  align-items: center;
}

.dd-title {
  font-size: 1.5625vw;
  font-weight: 600;
  color: @text-color-strong;
  lines: 1;
}

.dd-badge {
  font-size: 1.1459vw;
  color: @accent;
  margin-left: 0.8334vw;
  lines: 1;
}

.dd-sub {
  width: 47.9167vw;
  height: 5.2632vh;
  font-size: 1.1459vw;
  color: @text-color-dim;
  lines: 1;
  text-overflow: ellipsis;
  margin-top: 1.1279vh;
}

.dd-scroll {
  width: 47.9167vw;
  height: 61.6542vh;
  margin-top: 1.5038vh;
  overflow: hidden;
}

.dd-sec {
  width: 47.9167vw;
  font-size: 1.25vw;
  font-weight: 600;
  color: @accent;
  lines: 1;
  margin-bottom: 0.7519vh;
}

.dd-line {
  width: 47.9167vw;
  font-size: 1.1979vw;
  color: @text-color;
  lines: 4;
  margin-bottom: 0.7519vh;
}

.dd-gap {
  width: 47.9167vw;
  height: 2.2557vh;
}

.dd-btn {
  width: 28.3334vw;
  height: 15.0376vh;
  margin-top: 3.7594vh;
  flex-direction: row;
  align-items: center;
  justify-content: center;
  border-radius: 1.0417vw;
  background-color: @ctrl-background;
}

.dd-btn:active {
  opacity: 0.7;
}

.dd-btn-main {
  background-color: @accent;
  margin-top: 0;
}

.dd-btn-t {
  font-size: 1.3542vw;
  color: @text-color;
  lines: 1;
}

.dd-btn-t-main {
  font-size: 1.3542vw;
  font-weight: 600;
  color: #1A1005;
  lines: 1;
}

.dd-tip {
  width: 28.3334vw;
  height: 10.5264vh;
  margin-top: 3.0076vh;
  font-size: 1.0417vw;
  color: @text-color-dim;
  lines: 3;
  text-overflow: ellipsis;
}
</style>
