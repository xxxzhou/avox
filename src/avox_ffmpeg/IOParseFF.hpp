#pragma once

#include <chrono>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>

#include "FFHelper.hpp"
#include "avox/module/Json.hpp"
#include "avox/module/JsonOption.hpp"
#include "avox/module/RunTask.hpp"
#include "avox/source/AVSource.hpp"

namespace avox {

class PgsDecoder;

class IOParseFF : public AVSource, public RunTask {
public:
  IOParseFF();
  virtual ~IOParseFF();

protected:
  AVFormatContextPtr fmtCtx = nullptr;
  // http wrapper avio+段缓存(细节见 reopenInput 注释): httpPb=avio_open2 自开
  // 的底层 http 通道; wrapPb=fmtCtx->pb 指向的自定义 wrapper(缓冲 4MB);
  // bLieSize=avformat_open_input 窗口内 AVSEEK_SIZE 谎报开关(仅 IO 线程读写);
  // mdat1End=预扫所得第一个 mdat 末尾(0=未启用)
  AVIOContext* httpPb = nullptr;
  AVIOContextPtr wrapPb = nullptr;
  bool bLieSize = false;
  int64_t mdat1End = 0;
  // aviClipPos=RIFF 虚报族剪尾线(0=未启用), 线外读/抓一律按文件尾处理;
  // bAviNoSeekOpen=open_input 窗口内临时降 seekable 跳过 avidec 索引加载;
  // bAviNoOdml=ODML indx 族会话旗标: open 传 use_odml=0 免逐叶追读, idx1
  // 照常加载(索引/seek/时钟全保留)
  int64_t aviClipPos = 0;
  bool bAviNoSeekOpen = false;
  bool bAviNoOdml = false;
  // http 段缓存(仅 IO 线程碰): 病态交错封装(逐段拼装的 mp4, 音轨锚在头部/
  // 尾部, 与视频读位相距数十 MB)在 http 下按 DTS 交错吐包, 每包一次跨 MB
  // range 重连喂不动; 段缓存把 V/A 交替吸收进内存
  struct HttpSeg {
    int64_t off = 0;
    std::vector<uint8_t> data;
  };
  std::list<HttpSeg> segLru;  // 普通段, 超预算从链表尾驱逐
  std::list<HttpSeg> segPin;  // 锚点段(驱逐后短期重抓), 不参与普通驱逐
  std::unordered_map<int64_t, std::list<HttpSeg>::iterator> segIdxLru;
  std::unordered_map<int64_t, std::list<HttpSeg>::iterator> segIdxPin;
  std::unordered_map<int64_t, int64_t> segEvictMs;  // 段驱逐时刻, 重抓判锚点
  int64_t segLruBytes = 0;
  int64_t segPinBytes = 0;
  int64_t wrapPos = 0;  // wrapper 逻辑读位(seek 只记账, 底层位置归段抓取管)
  // 取段账(§六489 追二): 本任务取了几段、落在哪 —— 与 httpPb/wrapPb 两侧
  // 字节游标一起, 算「网络实拉 vs 解复用实耗」的白读量。仅 IO 线程写,
  // onClose(join 后)读
  int32_t segFetchN = 0;
  std::vector<int64_t> segFetchOffs;
  AVBSFContextPtr bsf = nullptr;
  std::vector<uint8_t> aacData;
  AudioDesc audioDesc = {};
  // 如果是直播流,可能存在aac extradata,需要把首帧的adts加入
  bool bAACExtradata = false;
  // 编码不支持而跳过的音频流号(parseStream 处): 包循环按流号丢弃, 不再株连
  // 整条音频(a08)
  std::set<int32_t> skipAudioStreams;
  // seek 窗口内为 true, 打断 IO 线程阻塞的 av_read_frame (线程安全)
  std::atomic<bool> bInterruptRead{false};
  // close/析构时置位, 打断 IO 线程阻塞的 av_read_frame: 不打断则 stopTask 的
  // join 干等到对端断开(回放流推完服务端不主动断, 曾挂 5 分钟)
  std::atomic<bool> bStopIo{false};
  // 读线程已退出主循环的确认(closeBounded 限时 join 的轮询信号)
  std::atomic<bool> bParseExited{false};
  // open 相位 deadline: 掐断 demuxer 内部不查 I/O 超时的重试/睡眠循环
  // (HLS live reload); 读取期不武装, live 等下一段合法
  std::atomic<bool> bOpenPhase{false};  // open 相位闸; interrupt 回调可能自命令线程读
  std::chrono::steady_clock::time_point openStartCk_{};  // IO 线程独占写读
  // open deadline 下限: 宿主把 io.timeout 调大时随之放宽, 不反掐慢源
  static constexpr int32_t kOpenDeadlineMs = 15000;
  // 最近一次 seekTo 的实际落点(seekTo 独占期写, cmdSeek 读)
  int64_t seekLandedMs_ = AV_NOPTS_VALUE;
  // IO 线程已退出 av_read_frame 的确认 (seekTo 等它再操作 fmtCtx)
  std::atomic<bool> bIoPausedAck{false};
  // EOF 停放(见 onRunTask): 读到尾不拆读线程 —— 拆了之后 seek 就是"无人读"的
  // 僵尸态。本地短文件最容易踩: 点播包队列上限 1000 包 ≥ 整文件包数, 起播毫秒级
  // 读满 → EOF → 之后任何 seek 都再也拿不到数据(录制产物缺失/画面静止)。
  std::atomic<bool> bEofReset{false};     // seekTo 成功后置位: 叫醒停放的读线程
  std::atomic<bool> bEofNotified{false};  // onComplete 每次 EOF 只报一次
  // seek 后等关键帧门闸: RM 等脏索引封装的 avformat_seek_file 落点不可靠,
  // 解码器从 P/B 帧起步缺参考 → 花屏散块(RM 真机片源断点续播必现)。seek 成功
  // 置位, 读循环丢视频包直到首个 KEY 包; 500 包防呆防不打 KEY 标志的封装
  std::atomic<bool> bWaitKeyframe{false};
  int32_t waitKeyframeDrops = 0;  // IO 线程专用计数
  // seek 落点校验预读包: 校验须直读 fmtCtx 才知道落点, 读出的包不能丢(音轨
  // 开头尤其不能缺), 暂存待读循环优先原序下发; 非关键视频包校验期即丢弃(与
  // 门闸同语义), 尾包是首个关键视频包。仅 seekTo 持 fmtCtx 独占期(IO 线程
  // bIoPausedAck 停放)写入, 读循环单清
  std::deque<AVPacket*> seekStash;
  // PGS 解码器(首个 PGS 流在轨扫描期即建): 以流索引喂包门控
  std::unique_ptr<PgsDecoder> pgsDec = nullptr;
  int32_t pgsStreamId = -1;  // PGS 解码器对应的 ffmpeg 流索引(非局部轨号)
  // 视频帧尺寸(首个非封面图视频流, 轨扫描期存档): PGS 图形平面按合成画布
  // (帧按基准降采样, >1080p 恒 1920x1080)重采样, 见 PgsDecoder::setCanvasSize
  int32_t videoFrameW = 0;
  int32_t videoFrameH = 0;
  // pgsDec/pgsStreamId 互斥: IO 线程(扫描期建/循环喂) vs 选轨线程重定向
  std::mutex pgsMtx;

private:
  // 解析IO流媒体格式
  bool parseStream(int32_t streamId, AVCodecParameters *codecpar);
  // 选轨重定向 PGS 解码器(AVSource 钩子覆写): 多 PGS 轨选轨不再钉死首条流
  void onSelectedSubtitle(int32_t localIndex) override;
  // avformat_open_input(重)打开, fmtCtx 接管; FFmpeg9 保底补查须重开, 不能同上下文二次探测
  int reopenInput();
// http 头部预扫(顺序读 64KB 窗口, 常规文件零额外连接): 识别「moov 之后跟
// mdat 且该 mdat 不延伸到文件尾」的多 box 结构(迅雷/Twitch 逐段落盘产物),
  bool prescanHttpBoxes();
  // 释放 wrapper+底层 avio: 先放 fmtCtx(CUSTOM_IO 下 close_input 不动 pb),
  // 再放 wrapper(缓冲随上下文一起), 最后 avio_closep 底层 http 通道
  void closeCustomAvio();
  // wrapper 回调: 读经段缓存服务, seek 只记账不触底层; 谎报窗口内 AVSEEK_SIZE
  // 返回 mdat1End, 其余 AVSEEK_SIZE 问底层真实大小
  static int wrapReadCb(void* opaque, uint8_t* buf, int size);
  static int64_t wrapSeekCb(void* opaque, int64_t offset, int whence);
  // 段缓存读: pos 所在段命中直拷, 未命中底层抓整段; 只服务段内区间, 跨段由
  // avio 下轮 fill_buffer 接力
  int wrapReadAt(uint8_t* buf, int size, int64_t pos);
  // 段命中(普通段提升 LRU 头), 未命中转抓取; 返回可服务段
  HttpSeg* touchHttpSeg(int64_t segStart);
  // 底层 seek+循环读抓整段(短读循环凑满, EOF 取实际量); bAnchor=true 入钉住区
  HttpSeg* fetchHttpSeg(int64_t segStart, bool bAnchor);
  // 单次抓取(fetchHttpSeg 的重试体): 失败返回 nullptr
  HttpSeg* fetchHttpSegOnce(int64_t segStart, bool bAnchor);
  // 驱逐对应区链表尾段: 记驱逐时刻(锚点判定)并摘表
  void evictHttpSeg(bool bPin);
  // PGS 位图字幕解码(§3.6): 选中该轨时 IO 循环喂包, 出 RGBA 画布
  bool parsePgsFrame(int32_t streamId, const AVPacket* pkt, int64_t ptsMs);
// seek 落点校验: 直读 fmtCtx 到首个视频包记落点(ms), 到首个关键视频包停
// (包数/时长兜底); 读出的包进 seekStash 回灌. 返回是否拿到视频落点.
// needKey=false(TS 等 KEY 标志恒缺的 demuxer): 拿到首视频包落点即回.
  bool verifySeekLanding(int32_t videoStreamId, int64_t& landedMs,
                         bool& sawKey, int32_t budgetMs = 1000,
                         bool needKey = true);
// flv 网络流 seek: 索引直跳(flvdec 自建索引不自用, 这里取目标前最近条目
// Range 落位) → 无覆盖时平均码率估算字节位直跳+tag 重同步+落点修正。原
  bool flvEstimateSeek(int64_t posMs, int32_t videoStreamId, int64_t& landedMs,
                       bool& sawKey);
  // TS 网络流 seek(同 flv 思路, 免 ff_seek_frame_binary 多次 Range 探测):
  // 索引直跳(mpegts 探测期自建)→平均码率直跳+线性修正; 失败回退二分
  bool tsEstimateSeek(int64_t posMs, int32_t videoStreamId, int64_t& landedMs,
                      bool& sawKey);
  // 从 from 起窗口扫 FLV tag 同步点(prevTagSize 自洽+type+零流号), 命中挪读位
  // 到 tag 头起始; 裸挪读位大概率落在 tag 数据中段, demuxer 需对齐边界
  bool flvResyncTag(int64_t from);
  // 首个非封面视频流(快跳/落点校验共用)
  int32_t firstVideoStreamId();
  // 清空 seekStash(av_packet_free)
  void clearSeekStash();
  bool parseH26xConfig(int32_t streamId, const uint8_t *extradata, int32_t size,
                       AVCodecID codeId);
  void parseAACConfig(int32_t streamId, const uint8_t *extradata, int32_t size);
  // RunTask
protected:
  virtual void onRunTask() override;

public:
  // 初始化，打开文件/网络流
  virtual bool onOpen() override;
  // 关闭
  virtual void onClose() override;
  // 有界关闭: demux 卡死(对抗输入)时 2s 内 detach 读线程并返回 false,
  // 调用方必须整体泄漏本对象(卡死线程引用着它, 防析构 UAF)
  virtual bool closeBounded(int32_t waitMs) override;
  // 最近一次 seekTo 的实际落点(ms)
  virtual int64_t lastSeekLandedMs() const override {
    return seekLandedMs_;
  }
  // seek 前预通知: 立即打断 IO 线程阻塞中的 av_read_frame(与 seekTo 内设 bInterruptRead 同效,
  // 但提前到 cmdSeek 撤背压的时刻, 快源读线程不会狂奔到 EOF)
  virtual void preSeek() override;
  // 暂停
  virtual void pause(bool bFlag) override;
  // 能seek吗?
  virtual SeekType seekType() const override;
  // 0-1
  virtual void seekTo(double progress) override;
  // 毫秒时间
  virtual bool seekTo(int64_t pos) override;
  // 返回总时长，单位毫秒
  virtual int64_t duration() const override;
  // 返回进度，0~1
  virtual double progress() const override;
  // ISourceInfo 1029 追加: 容器总码率/格式名(fmtCtx 可用时)
  virtual int64_t bitRate() override;
  virtual const char* formatName() override;

public:
  virtual bool vaild() { return running(); }
  virtual void onSpeed() override;
  // interrupt_callback 用: seek 窗口/close 后/open 相位超期时返回 true 打断
  bool interruptIo() const {
    if (bInterruptRead.load() || bStopIo.load()) {
      return true;
    }
    if (bOpenPhase) {
      const int64_t dl =
          timeoutMs > kOpenDeadlineMs ? timeoutMs : kOpenDeadlineMs;
      return std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - openStartCk_)
                 .count() > dl;
    }
    return false;
  }
};

}
