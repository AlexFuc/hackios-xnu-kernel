/*
 * SwitchToColorOS (waffle_switch_coloros.m)
 *
 * Standalone OnePlus 12 (waffle) Dual-Boot Switcher app for iOS 26.
 * Bundle ID: com.annibale.waffle.switchcoloros
 * Display Name: 切换 ColorOS
 *
 * Uses ONLY public UIKit + Foundation + POSIX/BSD sysctl APIs (ZERO PrivateFrameworks).
 * Compiles cleanly with:
 *   xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=16.0 \
 *     -Os -Wall -Wextra -Werror -fobjc-arc \
 *     -framework UIKit -framework Foundation \
 *     -o SwitchToColorOS waffle_switch_coloros.m
 *
 * Home Screen Icon note for staging into SwitchToColorOS.app:
 *   SwitchToColorOS-Info.plist references AppIcon60x60 (AppIcon60x60@3x.png, 180x180 RGBA PNG).
 *   A crisp 180x180 gradient + swap-arrows icon can be generated with Python stdlib (zlib+struct)
 *   during app bundle staging so SpringBoard shows a sharp Home Screen icon without external tools.
 */

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static const uint32_t kAnnibaleSwitchColorOSMagic = 0x434f4c4fu; /* 'COLO' */
static const char *kAnnibaleSwitchSysctlName = "kern.annibale_switch_android";

@interface SwitchViewController : UIViewController
@property (nonatomic, strong) UIButton *switchButton;
@property (nonatomic, strong) UIActivityIndicatorView *spinner;
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, assign) BOOL switching;
@end

@implementation SwitchViewController

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = [UIColor systemGroupedBackgroundColor];

	UIScrollView *scrollView = [[UIScrollView alloc] init];
	scrollView.translatesAutoresizingMaskIntoConstraints = NO;
	scrollView.alwaysBounceVertical = YES;
	[self.view addSubview:scrollView];

	UIView *contentView = [[UIView alloc] init];
	contentView.translatesAutoresizingMaskIntoConstraints = NO;
	[scrollView addSubview:contentView];

	UIStackView *rootStack = [[UIStackView alloc] init];
	rootStack.translatesAutoresizingMaskIntoConstraints = NO;
	rootStack.axis = UILayoutConstraintAxisVertical;
	rootStack.alignment = UIStackViewAlignmentFill;
	rootStack.spacing = 20.0;
	[contentView addSubview:rootStack];

	/* Header: Emblem + Badge + Title */
	UIStackView *headerStack = [[UIStackView alloc] init];
	headerStack.axis = UILayoutConstraintAxisVertical;
	headerStack.alignment = UIStackViewAlignmentCenter;
	headerStack.spacing = 12.0;

	UIView *iconContainer = [[UIView alloc] init];
	iconContainer.translatesAutoresizingMaskIntoConstraints = NO;
	iconContainer.backgroundColor = [UIColor colorWithRed:0.92 green:0.06 blue:0.18 alpha:1.0];
	iconContainer.layer.cornerRadius = 18.0;

	UIImageSymbolConfiguration *symCfg =
	    [UIImageSymbolConfiguration configurationWithPointSize:34.0 weight:UIImageSymbolWeightSemibold];
	UIImage *symImg = [UIImage systemImageNamed:@"arrow.triangle.2.circlepath" withConfiguration:symCfg];
	UIImageView *iconView = [[UIImageView alloc] initWithImage:symImg];
	iconView.translatesAutoresizingMaskIntoConstraints = NO;
	iconView.tintColor = [UIColor whiteColor];
	iconView.contentMode = UIViewContentModeScaleAspectFit;
	[iconContainer addSubview:iconView];

	[NSLayoutConstraint activateConstraints:@[
		[iconContainer.widthAnchor constraintEqualToConstant:72.0],
		[iconContainer.heightAnchor constraintEqualToConstant:72.0],
		[iconView.centerXAnchor constraintEqualToAnchor:iconContainer.centerXAnchor],
		[iconView.centerYAnchor constraintEqualToAnchor:iconContainer.centerYAnchor],
	]];
	[headerStack addArrangedSubview:iconContainer];

	UIView *badgePill = [[UIView alloc] init];
	badgePill.translatesAutoresizingMaskIntoConstraints = NO;
	badgePill.backgroundColor = [[UIColor systemRedColor] colorWithAlphaComponent:0.12];
	badgePill.layer.cornerRadius = 12.0;

	UILabel *badgeLabel = [[UILabel alloc] init];
	badgeLabel.translatesAutoresizingMaskIntoConstraints = NO;
	badgeLabel.text = @"OnePlus 12 Dual-Boot";
	badgeLabel.font = [UIFont systemFontOfSize:13.0 weight:UIFontWeightSemibold];
	badgeLabel.textColor = [UIColor systemRedColor];
	[badgePill addSubview:badgeLabel];

	[NSLayoutConstraint activateConstraints:@[
		[badgeLabel.topAnchor constraintEqualToAnchor:badgePill.topAnchor constant:5.0],
		[badgeLabel.bottomAnchor constraintEqualToAnchor:badgePill.bottomAnchor constant:-5.0],
		[badgeLabel.leadingAnchor constraintEqualToAnchor:badgePill.leadingAnchor constant:12.0],
		[badgeLabel.trailingAnchor constraintEqualToAnchor:badgePill.trailingAnchor constant:-12.0],
	]];
	[headerStack addArrangedSubview:badgePill];

	UILabel *titleLabel = [[UILabel alloc] init];
	titleLabel.text = @"切换 ColorOS";
	titleLabel.font = [UIFont systemFontOfSize:28.0 weight:UIFontWeightBold];
	titleLabel.textColor = [UIColor labelColor];
	titleLabel.textAlignment = NSTextAlignmentCenter;
	[headerStack addArrangedSubview:titleLabel];

	UILabel *subtitleLabel = [[UILabel alloc] init];
	subtitleLabel.text = @"安全保存当前数据并重启进入原厂 ColorOS";
	subtitleLabel.font = [UIFont systemFontOfSize:15.0 weight:UIFontWeightRegular];
	subtitleLabel.textColor = [UIColor secondaryLabelColor];
	subtitleLabel.textAlignment = NSTextAlignmentCenter;
	subtitleLabel.numberOfLines = 0;
	[headerStack addArrangedSubview:subtitleLabel];

	[rootStack addArrangedSubview:headerStack];

	/* Main Status Card */
	UIView *cardView = [[UIView alloc] init];
	cardView.translatesAutoresizingMaskIntoConstraints = NO;
	cardView.backgroundColor = [UIColor secondarySystemGroupedBackgroundColor];
	cardView.layer.cornerRadius = 18.0;

	UIStackView *cardStack = [[UIStackView alloc] init];
	cardStack.translatesAutoresizingMaskIntoConstraints = NO;
	cardStack.axis = UILayoutConstraintAxisVertical;
	cardStack.spacing = 14.0;
	[cardView addSubview:cardStack];

	[cardStack addArrangedSubview:[self makeSlotRowWithTitle:@"当前系统"
	                                                   value:@"iOS 26 (Slot A)"
	                                                dotColor:[UIColor systemGreenColor]]];

	UIView *divider = [[UIView alloc] init];
	divider.translatesAutoresizingMaskIntoConstraints = NO;
	divider.backgroundColor = [UIColor separatorColor];
	[divider.heightAnchor constraintEqualToConstant:0.5].active = YES;
	[cardStack addArrangedSubview:divider];

	[cardStack addArrangedSubview:[self makeSlotRowWithTitle:@"目标系统"
	                                                   value:@"ColorOS (Slot B)"
	                                                dotColor:[UIColor systemBlueColor]]];

	[NSLayoutConstraint activateConstraints:@[
		[cardStack.topAnchor constraintEqualToAnchor:cardView.topAnchor constant:18.0],
		[cardStack.bottomAnchor constraintEqualToAnchor:cardView.bottomAnchor constant:-18.0],
		[cardStack.leadingAnchor constraintEqualToAnchor:cardView.leadingAnchor constant:18.0],
		[cardStack.trailingAnchor constraintEqualToAnchor:cardView.trailingAnchor constant:-18.0],
	]];
	[rootStack addArrangedSubview:cardView];

	/* Safety Callout Card */
	UIView *safetyCard = [[UIView alloc] init];
	safetyCard.translatesAutoresizingMaskIntoConstraints = NO;
	safetyCard.backgroundColor = [[UIColor systemGreenColor] colorWithAlphaComponent:0.10];
	safetyCard.layer.cornerRadius = 14.0;

	UIStackView *safetyRow = [[UIStackView alloc] init];
	safetyRow.translatesAutoresizingMaskIntoConstraints = NO;
	safetyRow.axis = UILayoutConstraintAxisHorizontal;
	safetyRow.alignment = UIStackViewAlignmentCenter;
	safetyRow.spacing = 10.0;
	[safetyCard addSubview:safetyRow];

	UIImageSymbolConfiguration *shieldCfg =
	    [UIImageSymbolConfiguration configurationWithPointSize:18.0 weight:UIImageSymbolWeightMedium];
	UIImageView *shieldView =
	    [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"checkmark.shield.fill"
	                                               withConfiguration:shieldCfg]];
	shieldView.tintColor = [UIColor systemGreenColor];
	[shieldView setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
	[safetyRow addArrangedSubview:shieldView];

	UILabel *safetyLabel = [[UILabel alloc] init];
	safetyLabel.text = @"保留开机5秒菜单作保险，绝不修改ColorOS分区";
	safetyLabel.font = [UIFont systemFontOfSize:14.0 weight:UIFontWeightMedium];
	safetyLabel.textColor = [UIColor labelColor];
	safetyLabel.numberOfLines = 0;
	[safetyRow addArrangedSubview:safetyLabel];

	[NSLayoutConstraint activateConstraints:@[
		[safetyRow.topAnchor constraintEqualToAnchor:safetyCard.topAnchor constant:14.0],
		[safetyRow.bottomAnchor constraintEqualToAnchor:safetyCard.bottomAnchor constant:-14.0],
		[safetyRow.leadingAnchor constraintEqualToAnchor:safetyCard.leadingAnchor constant:14.0],
		[safetyRow.trailingAnchor constraintEqualToAnchor:safetyCard.trailingAnchor constant:-14.0],
	]];
	[rootStack addArrangedSubview:safetyCard];

	/* Primary Action Button */
	UIButtonConfiguration *btnCfg = [UIButtonConfiguration filledButtonConfiguration];
	btnCfg.title = @"立即切换到 ColorOS";
	btnCfg.baseBackgroundColor = [UIColor colorWithRed:0.92 green:0.06 blue:0.18 alpha:1.0];
	btnCfg.baseForegroundColor = [UIColor whiteColor];
	btnCfg.cornerStyle = UIButtonConfigurationCornerStyleLarge;
	btnCfg.contentInsets = NSDirectionalEdgeInsetsMake(16.0, 20.0, 16.0, 20.0);
	btnCfg.titleTextAttributesTransformer = ^NSDictionary<NSAttributedStringKey, id> *(
	    NSDictionary<NSAttributedStringKey, id> *incoming) {
		NSMutableDictionary<NSAttributedStringKey, id> *attrs = [incoming mutableCopy];
		attrs[NSFontAttributeName] = [UIFont systemFontOfSize:17.0 weight:UIFontWeightSemibold];
		return attrs;
	};

	self.switchButton = [UIButton buttonWithConfiguration:btnCfg primaryAction:nil];
	self.switchButton.translatesAutoresizingMaskIntoConstraints = NO;
	[self.switchButton addTarget:self
	                      action:@selector(didTapSwitchButton:)
	            forControlEvents:UIControlEventTouchUpInside];
	[self.switchButton.heightAnchor constraintGreaterThanOrEqualToConstant:54.0].active = YES;
	[rootStack addArrangedSubview:self.switchButton];

	/* Progress Row */
	UIStackView *progressStack = [[UIStackView alloc] init];
	progressStack.axis = UILayoutConstraintAxisHorizontal;
	progressStack.alignment = UIStackViewAlignmentCenter;
	progressStack.distribution = UIStackViewDistributionFill;
	progressStack.spacing = 8.0;

	self.spinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleMedium];
	self.spinner.hidesWhenStopped = YES;
	[progressStack addArrangedSubview:self.spinner];

	self.statusLabel = [[UILabel alloc] init];
	self.statusLabel.font = [UIFont systemFontOfSize:13.0 weight:UIFontWeightRegular];
	self.statusLabel.textColor = [UIColor secondaryLabelColor];
	self.statusLabel.textAlignment = NSTextAlignmentCenter;
	self.statusLabel.numberOfLines = 0;
	self.statusLabel.text = @"";
	[progressStack addArrangedSubview:self.statusLabel];

	UIStackView *progressCenter = [[UIStackView alloc] initWithArrangedSubviews:@[progressStack]];
	progressCenter.axis = UILayoutConstraintAxisVertical;
	progressCenter.alignment = UIStackViewAlignmentCenter;
	[rootStack addArrangedSubview:progressCenter];

	/* Layout Constraints */
	UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
	[NSLayoutConstraint activateConstraints:@[
		[scrollView.topAnchor constraintEqualToAnchor:safe.topAnchor],
		[scrollView.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor],
		[scrollView.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor],
		[scrollView.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor],

		[contentView.topAnchor constraintEqualToAnchor:scrollView.contentLayoutGuide.topAnchor],
		[contentView.bottomAnchor constraintEqualToAnchor:scrollView.contentLayoutGuide.bottomAnchor],
		[contentView.leadingAnchor constraintEqualToAnchor:scrollView.contentLayoutGuide.leadingAnchor],
		[contentView.trailingAnchor constraintEqualToAnchor:scrollView.contentLayoutGuide.trailingAnchor],
		[contentView.widthAnchor constraintEqualToAnchor:scrollView.frameLayoutGuide.widthAnchor],

		[rootStack.topAnchor constraintEqualToAnchor:contentView.topAnchor constant:36.0],
		[rootStack.bottomAnchor constraintEqualToAnchor:contentView.bottomAnchor constant:-28.0],
		[rootStack.leadingAnchor constraintEqualToAnchor:contentView.leadingAnchor constant:20.0],
		[rootStack.trailingAnchor constraintEqualToAnchor:contentView.trailingAnchor constant:-20.0],
	]];
}

- (UIView *)makeSlotRowWithTitle:(NSString *)title value:(NSString *)value dotColor:(UIColor *)dotColor
{
	UIStackView *row = [[UIStackView alloc] init];
	row.axis = UILayoutConstraintAxisHorizontal;
	row.alignment = UIStackViewAlignmentCenter;
	row.spacing = 10.0;

	UIView *dot = [[UIView alloc] init];
	dot.translatesAutoresizingMaskIntoConstraints = NO;
	dot.backgroundColor = dotColor;
	dot.layer.cornerRadius = 5.0;
	[NSLayoutConstraint activateConstraints:@[
		[dot.widthAnchor constraintEqualToConstant:10.0],
		[dot.heightAnchor constraintEqualToConstant:10.0],
	]];

	UILabel *titleLbl = [[UILabel alloc] init];
	titleLbl.text = title;
	titleLbl.font = [UIFont systemFontOfSize:15.0 weight:UIFontWeightRegular];
	titleLbl.textColor = [UIColor secondaryLabelColor];
	[titleLbl setContentHuggingPriority:UILayoutPriorityDefaultHigh forAxis:UILayoutConstraintAxisHorizontal];

	UILabel *valueLbl = [[UILabel alloc] init];
	valueLbl.text = value;
	valueLbl.font = [UIFont systemFontOfSize:16.0 weight:UIFontWeightSemibold];
	valueLbl.textColor = [UIColor labelColor];
	valueLbl.textAlignment = NSTextAlignmentRight;

	[row addArrangedSubview:dot];
	[row addArrangedSubview:titleLbl];
	[row addArrangedSubview:valueLbl];
	return row;
}

- (void)didTapSwitchButton:(id)sender
{
	(void)sender;
	if (self.switching) {
		return;
	}

	UIAlertController *confirm =
	    [UIAlertController alertControllerWithTitle:@"确认切换到 ColorOS？"
	                                        message:@"手机将安全保存数据并重启进入原厂 ColorOS。"
	                                 preferredStyle:UIAlertControllerStyleAlert];

	UIAlertAction *cancelAction = [UIAlertAction actionWithTitle:@"取消"
	                                                       style:UIAlertActionStyleCancel
	                                                     handler:nil];

	__weak typeof(self) weakSelf = self;
	UIAlertAction *confirmAction =
	    [UIAlertAction actionWithTitle:@"确认切换"
	                             style:UIAlertActionStyleDestructive
	                           handler:^(UIAlertAction *action) {
		                           (void)action;
		                           [weakSelf performSwitchToColorOS];
	                           }];

	[confirm addAction:cancelAction];
	[confirm addAction:confirmAction];
	[self presentViewController:confirm animated:YES completion:nil];
}

- (void)performSwitchToColorOS
{
	self.switching = YES;
	self.switchButton.enabled = NO;
	self.statusLabel.text = @"正在同步数据并切换至 ColorOS...";
	[self.spinner startAnimating];

	__weak typeof(self) weakSelf = self;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		sync();
		usleep(250000);
		uint32_t magic = kAnnibaleSwitchColorOSMagic;
		int rc = sysctlbyname(kAnnibaleSwitchSysctlName, NULL, NULL, &magic, sizeof(magic));
		int savedErrno = (rc != 0) ? errno : 0;

		dispatch_async(dispatch_get_main_queue(), ^{
			__strong typeof(weakSelf) strongSelf = weakSelf;
			if (strongSelf == nil) {
				return;
			}
			if (rc != 0) {
				[strongSelf.spinner stopAnimating];
				strongSelf.switching = NO;
				strongSelf.switchButton.enabled = YES;
				strongSelf.statusLabel.text = @"切换失败，当前仍处于 iOS 26";
				NSString *errDesc = [NSString stringWithUTF8String:strerror(savedErrno)];
				NSString *hint = @"";
				if (savedErrno == ENOENT) {
					hint = @"\n\n内核未注册 kern.annibale_switch_android 接口，请确认已刷入支持双系统切换的内核。";
				} else if (savedErrno == EPERM || savedErrno == EACCES) {
					hint = @"\n\n权限不足，无法写入内核切换控制接口。";
				}
				NSString *msg = [NSString stringWithFormat:
				    @"调用 sysctlbyname(\"%s\") 失败。\nerrno = %d (%@)%@",
				    kAnnibaleSwitchSysctlName, savedErrno, errDesc ?: @"unknown", hint];

				UIAlertController *errAlert =
				    [UIAlertController alertControllerWithTitle:@"切换到 ColorOS 失败"
				                                        message:msg
				                                 preferredStyle:UIAlertControllerStyleAlert];
				[errAlert addAction:[UIAlertAction actionWithTitle:@"好"
				                                             style:UIAlertActionStyleDefault
				                                           handler:nil]];
				[strongSelf presentViewController:errAlert animated:YES completion:nil];
			} else {
				/* Phone is rebooting into ColorOS: keep spinner active and switchButton disabled. */
				strongSelf.statusLabel.text = @"已发送切换指令，设备即将重启进入 ColorOS...";
			}
		});
	});
}

@end

@interface SwitchSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation SwitchSceneDelegate

- (void)scene:(UIScene *)scene
    willConnectToSession:(UISceneSession *)session
                 options:(UISceneConnectionOptions *)connectionOptions
{
	(void)session;
	(void)connectionOptions;
	if (![scene isKindOfClass:[UIWindowScene class]]) {
		return;
	}
	UIWindowScene *windowScene = (UIWindowScene *)scene;
	self.window = [[UIWindow alloc] initWithWindowScene:windowScene];
	self.window.rootViewController = [[SwitchViewController alloc] init];
	[self.window makeKeyAndVisible];
}

@end

@interface SwitchAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation SwitchAppDelegate

- (UISceneConfiguration *)application:(UIApplication *)application
    configurationForConnectingSceneSession:(UISceneSession *)connectingSceneSession
                                   options:(UISceneConnectionOptions *)options
{
	(void)application;
	(void)options;
	UISceneConfiguration *config =
	    [[UISceneConfiguration alloc] initWithName:@"Default Configuration"
	                                   sessionRole:connectingSceneSession.role];
	config.delegateClass = [SwitchSceneDelegate class];
	return config;
}

@end

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([SwitchAppDelegate class]));
	}
}
