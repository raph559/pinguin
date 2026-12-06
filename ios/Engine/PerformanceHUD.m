#import "PerformanceHUD.h"
#import <QuartzCore/QuartzCore.h>
#include <mach/mach.h>
#include <math.h>
#include <os/proc.h>

static const double HUDSamplePeriod = 0.5;
static const double HUDHistorySeconds = 30;
static const PerformanceHUDMetrics HUDFrameMetrics =
    PerformanceHUDFPS | PerformanceHUDFrameInterval | PerformanceHUDFrameGraph | PerformanceHUDGPU;
enum { HUDHistoryCapacity = 64 };

typedef struct {
    double time;
    double value;
} HUDPoint;

static UILabel *hudLabel(CGFloat size, UIFontWeight weight, BOOL number) {
    UILabel *label = [UILabel new];
    UIFont *font = number ? [UIFont monospacedDigitSystemFontOfSize:size weight:weight]
                          : [UIFont systemFontOfSize:size weight:weight];
    label.font = [[UIFontMetrics metricsForTextStyle:UIFontTextStyleCaption1] scaledFontForFont:font
                                                                             maximumPointSize:size + 3];
    label.adjustsFontForContentSizeCategory = YES;
    label.textColor = UIColor.whiteColor;
    return label;
}

static void setHUDValue(UILabel *label, NSString *value) {
    label.text = value;
    label.accessibilityValue = [value isEqualToString:@"—"] ? @"No current sample" : value;
}

@interface HUDHistoryView : UIView
- (instancetype)initWithTitle:(NSString *)title units:(NSString *)units step:(double)step;
- (void)append:(double)value at:(double)time;
- (void)reset;
@end

@implementation HUDHistoryView {
    UILabel *_range;
    NSString *_title, *_units;
    HUDPoint _points[HUDHistoryCapacity];
    unsigned _next, _count;
    double _minimum, _maximum, _step;
}

- (instancetype)initWithTitle:(NSString *)title units:(NSString *)units step:(double)step {
    if ((self = [super initWithFrame:CGRectZero])) {
        _title = [title copy];
        _units = [units copy];
        _step = step;
        self.opaque = NO;
        self.isAccessibilityElement = YES;
        self.accessibilityLabel = [NSString stringWithFormat:@"%@ history over %g seconds", title, HUDHistorySeconds];
        _range = hudLabel(10, UIFontWeightMedium, YES);
        _range.textColor = [UIColor colorWithWhite:0.80 alpha:1];
        _range.isAccessibilityElement = NO;
        _range.translatesAutoresizingMaskIntoConstraints = NO;
        [self addSubview:_range];
        NSLayoutConstraint *height = [self.heightAnchor constraintEqualToConstant:42];
        height.priority = UILayoutPriorityRequired - 1;
        [NSLayoutConstraint activateConstraints:@[
            [_range.topAnchor constraintEqualToAnchor:self.topAnchor constant:1],
            [_range.leadingAnchor constraintEqualToAnchor:self.leadingAnchor],
            [_range.trailingAnchor constraintEqualToAnchor:self.trailingAnchor],
            height,
        ]];
        [self reset];
    }
    return self;
}

- (void)reset {
    _next = _count = 0;
    _range.text = [NSString stringWithFormat:@"%@ · collecting samples", _title];
    self.accessibilityValue = @"Collecting samples";
    [self setNeedsDisplay];
}

- (void)append:(double)value at:(double)time {
    _points[_next] = (HUDPoint){time, value};
    _next = (_next + 1) % HUDHistoryCapacity;
    _count = MIN(_count + 1, HUDHistoryCapacity);

    double firstTime = time - HUDHistorySeconds;
    double low = INFINITY, high = 0;
    for (unsigned index = 0; index < _count; index++) {
        HUDPoint point = _points[(_next + HUDHistoryCapacity - _count + index) % HUDHistoryCapacity];
        if (point.time < firstTime || !isfinite(point.value)) continue;
        low = fmin(low, point.value);
        high = fmax(high, point.value);
    }
    _minimum = isfinite(low) ? fmax(0, floor(low / _step) * _step) : 0;
    _maximum = fmax(_minimum + _step, ceil(high / _step) * _step);
    _range.text = isfinite(low) ? [NSString stringWithFormat:@"%@ · %.0f–%.0f %@", _title, _minimum, _maximum, _units]
                               : [NSString stringWithFormat:@"%@ · no samples", _title];
    self.accessibilityValue = isfinite(value) ? [NSString stringWithFormat:@"Latest %.1f %@", value, _units]
                                             : @"No current sample";
    [self setNeedsDisplay];
}

- (void)drawRect:(CGRect)rect {
    if (!_count) return;
    CGRect area = CGRectInset(self.bounds, 1, 0);
    CGFloat top = CGRectGetMaxY(_range.frame) + 3;
    area.origin.y = top;
    area.size.height = CGRectGetHeight(self.bounds) - top - 1;
    CGContextRef context = UIGraphicsGetCurrentContext();
    CGContextSetStrokeColorWithColor(context, [UIColor colorWithWhite:1 alpha:0.24].CGColor);
    CGContextSetLineWidth(context, 1);
    for (unsigned line = 0; line < 2; line++) {
        CGFloat y = top + line * area.size.height;
        CGContextMoveToPoint(context, CGRectGetMinX(area), y);
        CGContextAddLineToPoint(context, CGRectGetMaxX(area), y);
    }
    CGContextStrokePath(context);

    UIColor *trace = [UIColor colorWithRed:0.48 green:0.88 blue:0.75 alpha:1];
    CGContextSetStrokeColorWithColor(context, trace.CGColor);
    CGContextSetFillColorWithColor(context, trace.CGColor);
    CGContextSetLineWidth(context, 1.5);
    CGContextSetLineJoin(context, kCGLineJoinRound);
    double lastTime = _points[(_next + HUDHistoryCapacity - 1) % HUDHistoryCapacity].time;
    double firstTime = lastTime - HUDHistorySeconds;
    double previousTime = 0;
    CGPoint last = CGPointZero;
    for (unsigned index = 0; index < _count; index++) {
        HUDPoint point = _points[(_next + HUDHistoryCapacity - _count + index) % HUDHistoryCapacity];
        if (point.time < firstTime || !isfinite(point.value)) {
            previousTime = 0;
            continue;
        }
        double x = (point.time - firstTime) / HUDHistorySeconds;
        double y = (_maximum - point.value) / (_maximum - _minimum);
        last = CGPointMake(CGRectGetMinX(area) + x * area.size.width, top + y * area.size.height);
        if (previousTime && point.time - previousTime <= 4 * HUDSamplePeriod)
            CGContextAddLineToPoint(context, last.x, last.y);
        else
            CGContextMoveToPoint(context, last.x, last.y);
        previousTime = point.time;
    }
    CGContextStrokePath(context);
    if (previousTime)
        CGContextFillEllipseInRect(context, CGRectMake(last.x - 1.5, last.y - 1.5, 3, 3));
}
@end

static double physicalFootprintMiB(void) {
    task_vm_info_data_t info = {0};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS ||
        count < TASK_VM_INFO_REV1_COUNT)
        return NAN;
    return info.phys_footprint / 1048576.0;
}

@implementation PerformanceHUD {
    __weak id<PerformanceHUDSource> _source;
    PerformanceHUDMetrics _metrics;
    NSTimer *_timer;
    double _sampledAt;
    uint64_t _gpuBusy;
    BOOL _frameHasBaseline, _gpuHasBaseline;
    UIStackView *_rows;
    UILabel *_fps, *_interval, *_memory, *_headroom, *_gpu, *_thermal;
    HUDHistoryView *_frameHistory, *_memoryHistory;
}

- (instancetype)initWithSource:(id<PerformanceHUDSource>)source {
    if ((self = [super initWithFrame:CGRectZero])) {
        _source = source;
        self.backgroundColor = [UIColor colorWithWhite:0.06 alpha:0.92];
        self.layer.cornerRadius = 9;
        self.userInteractionEnabled = NO;
        self.hidden = YES;
        _rows = [UIStackView new];
        _rows.axis = UILayoutConstraintAxisVertical;
        _rows.spacing = 3;
        _rows.translatesAutoresizingMaskIntoConstraints = NO;
        [self addSubview:_rows];
        [NSLayoutConstraint activateConstraints:@[
            [_rows.topAnchor constraintEqualToAnchor:self.topAnchor constant:7],
            [_rows.bottomAnchor constraintEqualToAnchor:self.bottomAnchor constant:-7],
            [_rows.leadingAnchor constraintEqualToAnchor:self.leadingAnchor constant:9],
            [_rows.trailingAnchor constraintEqualToAnchor:self.trailingAnchor constant:-9],
        ]];
        _fps = [self addMetric:@"Displayed FPS"];
        _interval = [self addMetric:@"Frame interval"];
        _frameHistory = [[HUDHistoryView alloc] initWithTitle:@"Frame peak" units:@"ms" step:5];
        [_rows addArrangedSubview:_frameHistory];
        _memory = [self addMetric:@"Process RAM"];
        _memoryHistory = [[HUDHistoryView alloc] initWithTitle:@"RAM" units:@"MiB" step:16];
        [_rows addArrangedSubview:_memoryHistory];
        _headroom = [self addMetric:@"RAM headroom"];
        _gpu = [self addMetric:@"GPU busy / frame"];
        _thermal = [self addMetric:@"Thermal state"];
    }
    return self;
}

- (UILabel *)addMetric:(NSString *)name {
    UILabel *caption = hudLabel(11, UIFontWeightMedium, NO);
    caption.text = name;
    caption.textColor = [UIColor colorWithWhite:0.80 alpha:1];
    [caption setContentCompressionResistancePriority:UILayoutPriorityDefaultLow forAxis:UILayoutConstraintAxisHorizontal];
    UILabel *value = hudLabel(12, UIFontWeightSemibold, YES);
    value.textAlignment = NSTextAlignmentRight;
    value.accessibilityLabel = name;
    setHUDValue(value, @"—");
    caption.isAccessibilityElement = NO;
    UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[caption, value]];
    row.spacing = 5;
    row.alignment = UIStackViewAlignmentFirstBaseline;
    [_rows addArrangedSubview:row];
    return value;
}

- (void)showMetrics:(PerformanceHUDMetrics)metrics {
    if (_metrics == metrics) return;
    PerformanceHUDMetrics previous = _metrics;
    PerformanceHUDMetrics added = metrics & ~previous;
    _metrics = metrics;
    BOOL trackFrames = (metrics & HUDFrameMetrics) != 0;
    if (trackFrames != ((previous & HUDFrameMetrics) != 0)) {
        [_source setHUDFrameTracking:trackFrames];
        _frameHasBaseline = !previous;
    }
    self.hidden = !metrics;
    if (!metrics) {
        [_timer invalidate];
        _timer = nil;
        return;
    }

    _fps.superview.hidden = !(metrics & PerformanceHUDFPS);
    _interval.superview.hidden = !(metrics & PerformanceHUDFrameInterval);
    _memory.superview.hidden = !(metrics & PerformanceHUDMemory);
    _headroom.superview.hidden = !(metrics & PerformanceHUDMemoryHeadroom);
    _gpu.superview.hidden = !(metrics & PerformanceHUDGPU);
    _thermal.superview.hidden = !(metrics & PerformanceHUDThermal);
    _frameHistory.hidden = !(metrics & PerformanceHUDFrameGraph);
    _memoryHistory.hidden = !(metrics & PerformanceHUDMemoryGraph);
    if (added & PerformanceHUDFPS) setHUDValue(_fps, @"—");
    if (added & PerformanceHUDFrameInterval) setHUDValue(_interval, @"—");
    if (added & PerformanceHUDMemory) setHUDValue(_memory, @"—");
    if (added & PerformanceHUDMemoryHeadroom) setHUDValue(_headroom, @"—");
    if (added & PerformanceHUDThermal) setHUDValue(_thermal, @"—");
    if (added & PerformanceHUDFrameGraph) [_frameHistory reset];
    if (added & PerformanceHUDMemoryGraph) [_memoryHistory reset];
    if (added & PerformanceHUDGPU) {
        setHUDValue(_gpu, @"—");
        _gpuHasBaseline = !previous;
        if (_gpuHasBaseline) _gpuBusy = [_source hudGPUBusyNanoseconds];
    }
    if (_timer) return;
    _sampledAt = CACurrentMediaTime();
    __weak PerformanceHUD *weak = self;
    _timer = [NSTimer timerWithTimeInterval:HUDSamplePeriod repeats:YES block:^(NSTimer *timer) {
        PerformanceHUD *hud = weak;
        if (hud) [hud sample];
        else [timer invalidate];
    }];
    _timer.tolerance = 0.1;
    [NSRunLoop.mainRunLoop addTimer:_timer forMode:NSRunLoopCommonModes];
}

- (void)sample {
    double now = CACurrentMediaTime();
    double elapsed = now - _sampledAt;
    if (elapsed <= 0) return;
    _sampledAt = now;
    PerformanceFrameSample sample = {0};
    BOOL haveFrameSample = _frameHasBaseline;
    if (_metrics & HUDFrameMetrics) {
        sample = [_source takeHUDFrameSample];
        _frameHasBaseline = YES;
    }
    if (_metrics & PerformanceHUDFPS)
        setHUDValue(_fps, haveFrameSample ? [NSString stringWithFormat:@"%.1f", sample.frames / elapsed] : @"—");
    if (_metrics & PerformanceHUDFrameInterval)
        setHUDValue(_interval, haveFrameSample && sample.intervals
            ? [NSString stringWithFormat:@"%.1f ms", sample.intervalSeconds * 1000 / sample.intervals] : @"—");
    if (_metrics & PerformanceHUDFrameGraph)
        [_frameHistory append:haveFrameSample && sample.intervals ? sample.longestSeconds * 1000 : NAN at:now];

    if (_metrics & (PerformanceHUDMemory | PerformanceHUDMemoryGraph)) {
        double ram = physicalFootprintMiB();
        if (_metrics & PerformanceHUDMemory)
            setHUDValue(_memory, isfinite(ram) ? [NSString stringWithFormat:@"%.0f MiB", ram] : @"—");
        if (_metrics & PerformanceHUDMemoryGraph)
            [_memoryHistory append:ram at:now];
    }
    if (_metrics & PerformanceHUDMemoryHeadroom)
        setHUDValue(_headroom, [NSString stringWithFormat:@"%.0f MiB", os_proc_available_memory() / 1048576.0]);
    if (_metrics & PerformanceHUDGPU) {
        uint64_t busy = [_source hudGPUBusyNanoseconds], delta = busy - _gpuBusy;
        setHUDValue(_gpu, haveFrameSample && _gpuHasBaseline && sample.frames && delta
            ? [NSString stringWithFormat:@"%.1f ms", delta / 1e6 / sample.frames] : @"—");
        _gpuBusy = busy;
        _gpuHasBaseline = YES;
    }
    if (_metrics & PerformanceHUDThermal) {
        static NSString *const states[] = {@"Nominal", @"Fair", @"Serious", @"Critical"};
        NSProcessInfoThermalState state = NSProcessInfo.processInfo.thermalState;
        setHUDValue(_thermal, state <= NSProcessInfoThermalStateCritical ? states[state] : @"—");
    }
}
@end
