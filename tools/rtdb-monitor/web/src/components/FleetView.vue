<template>
  <div class="fleet-view">
    <div class="toolbar">
      <div>
        <div class="title">PLC 总览</div>
        <div class="subtitle">经设备代理轮询各 PLC 的 rtdbd 只读状态；“在线”=探针 RPC 可达，不代表点位数据新鲜</div>
      </div>
      <div class="spacer" />
      <el-switch v-model="auto" active-text="自动 3s" inactive-text="手动" />
      <el-button :icon="Refresh" @click="load">刷新</el-button>
    </div>

    <el-row :gutter="12" class="cards">
      <el-col :span="6">
        <el-card shadow="never">
          <div class="card-label">在线节点</div>
          <div class="card-value">{{ onlineCount }} / {{ nodes.length }}</div>
        </el-card>
      </el-col>
      <el-col :span="6">
        <el-card shadow="never">
          <div class="card-label">最新采集</div>
          <div class="card-value small">{{ generatedAt || '—' }}</div>
        </el-card>
      </el-col>
      <el-col :span="6">
        <el-card shadow="never">
          <div class="card-label">最大 epoch</div>
          <div class="card-value">{{ maxEpoch }}</div>
        </el-card>
      </el-col>
      <el-col :span="6">
        <el-card shadow="never">
          <div class="card-label">异常节点</div>
          <div class="card-value">{{ nodes.length - onlineCount }}</div>
        </el-card>
      </el-col>
    </el-row>

    <el-table :data="nodes" border stripe v-loading="loading" style="width: 100%">
      <el-table-column label="节点" min-width="140">
        <template #default="{ row }">
          <div class="node-id">{{ row.id }}</div>
          <div class="node-host">{{ row.host }}:{{ row.port }}</div>
        </template>
      </el-table-column>
      <el-table-column label="状态" width="100">
        <template #default="{ row }">
          <el-tag :type="row.online ? 'success' : 'danger'" size="small">
            {{ row.online ? '在线' : '离线' }}
          </el-tag>
        </template>
      </el-table-column>
      <el-table-column label="epoch(cur/max)" width="130">
        <template #default="{ row }">{{ epoch(row) }}</template>
      </el-table-column>
      <el-table-column label="peer(hello/valid)" width="140">
        <template #default="{ row }">{{ peer(row) }}</template>
      </el-table-column>
      <el-table-column label="connector" width="120">
        <template #default="{ row }">{{ connector(row) }}</template>
      </el-table-column>
      <el-table-column label="成员" width="90">
        <template #default="{ row }">{{ members(row) }}</template>
      </el-table-column>
      <el-table-column label="点位数" width="100">
        <template #default="{ row }">{{ pointTotal(row) }}</template>
      </el-table-column>
      <el-table-column label="pull 次数" width="100" prop="pulls" />
      <el-table-column label="快照帧/点" width="120">
        <template #default="{ row }">{{ frames(row) }}</template>
      </el-table-column>
      <el-table-column label="墙钟(ms)" width="110">
        <template #default="{ row }">{{ row.stats?.snapshot?.wall_ms ?? '—' }}</template>
      </el-table-column>
      <el-table-column label="RBE hit/miss" width="130">
        <template #default="{ row }">{{ rbe(row) }}</template>
      </el-table-column>
      <el-table-column label="defer/leak" width="120">
        <template #default="{ row }">{{ defer(row) }}</template>
      </el-table-column>
      <el-table-column label="错误" min-width="220">
        <template #default="{ row }">
          <span v-if="row.error" class="error">{{ row.error }}</span>
          <span v-else>—</span>
        </template>
      </el-table-column>
    </el-table>
  </div>
</template>

<script setup>
import { ref, computed, onMounted, onBeforeUnmount, watch } from 'vue'
import { Refresh } from '@element-plus/icons-vue'
import { api } from '../api.js'

const nodes = ref([])
const generatedAt = ref('')
const loading = ref(false)
const auto = ref(true)
let timer = null

const onlineCount = computed(() => nodes.value.filter(n => n.online).length)
const maxEpoch = computed(() => Math.max(0, ...nodes.value
  .filter(n => n.online)
  .map(n => Number(n.stats?.sync?.current_epoch || 0))))

function epoch(row) {
  const s = row.stats?.sync
  return s ? `${s.current_epoch}/${s.known_max_epoch}` : '—'
}
function peer(row) {
  const s = row.stats?.sync
  return s ? `${s.hello_count}/${s.peer_state_valid_count}` : '—'
}
function connector(row) {
  const s = row.stats?.sync
  return s ? `${s.connector_connected_n}/${s.connector_n}` : '—'
}
function frames(row) {
  const s = row.stats?.snapshot
  return s ? `${s.frames}/${s.point_count}` : '—'
}
// v3.12.1：集群成员数与**配置点位数**（与快照计数器分列，避免被读成 0 点位）。
function members(row) {
  const c = row.stats?.cluster
  if (!c || c.members === null || c.members === undefined) return '—'
  return String(c.members)
}
function pointTotal(row) {
  const c = row.stats?.cluster
  if (!c || c.point_total === null || c.point_total === undefined) return '—'
  return c.point_total_capped ? `${c.point_total}+` : String(c.point_total)
}
function rbe(row) {
  const s = row.stats?.notify_gate
  return s ? `${s.rbe_gate_hits}/${s.rbe_gate_misses}` : '—'
}
function defer(row) {
  const s = row.stats
  if (!s) return '—'
  return `${s.defer?.deferred_ops ?? '—'}/${s.notify_gate?.peer_notify_leak ?? '—'}`
}

async function load() {
  loading.value = true
  try {
    const data = await api.getFleet()
    nodes.value = data.nodes || []
    generatedAt.value = data.generated_at || ''
  } catch (e) {
    nodes.value = []
    generatedAt.value = ''
    console.error(e)
  } finally {
    loading.value = false
  }
}

watch(auto, (on) => {
  if (timer) clearInterval(timer)
  timer = on ? setInterval(load, 3000) : null
})

onMounted(() => {
  load()
  if (auto.value) timer = setInterval(load, 3000)
})
onBeforeUnmount(() => { if (timer) clearInterval(timer) })
</script>

<style scoped>
.fleet-view { padding: 4px; }
.toolbar { display: flex; align-items: center; gap: 12px; margin-bottom: 12px; }
.title { font-size: 18px; font-weight: 600; }
.subtitle { font-size: 12px; color: #909399; }
.spacer { flex: 1; }
.cards { margin-bottom: 12px; }
.card-label { font-size: 12px; color: #909399; }
.card-value { font-size: 24px; font-weight: 600; }
.card-value.small { font-size: 14px; }
.node-id { font-weight: 600; }
.node-host, .error { font-size: 12px; color: #909399; }
.error { color: #f56c6c; }
</style>
