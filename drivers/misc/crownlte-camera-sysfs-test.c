// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for crownlte-camera-sysfs (camera M0). Included at the end of
 * crownlte-camera-sysfs.c, so the tests see the driver's statics. The device
 * tree nodes come from overlays (crownlte-camera-sysfs-test*.dtso) that add
 * nodes under their own names (/kunit-crownlte-camera-sysfs*), never a real
 * /camera-sysfs node, and are removed again after each case. Every case
 * skips when the live tree already has a samsung,crownlte-camera-sysfs node
 * or an instance owns class "camera" (a KUNIT_ALL_TESTS build on the phone
 * DTB), so the tests never disturb a real instance.
 *
 * The table below restates the file list of Documentation/crownlte/camera-m0.md
 * independently of the driver's table; the host check
 * (tools/testing/crownlte/camera-m0-check.py) compares them.
 */

#include <linux/kdev_t.h>
#include <linux/kernfs.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/property.h>
#include <linux/slab.h>

#include <kunit/of.h>
#include <kunit/test.h>

#define CAM_TEST_NODE	"/kunit-crownlte-camera-sysfs"
#define CAM_TEST_NODE2	"/kunit-crownlte-camera-sysfs-2"
#define CAM_COMPATIBLE	"samsung,crownlte-camera-sysfs"

struct cam_expect {
	const char *dev;
	const char *file;
	umode_t mode;
	const char *show;
};

/* camera-m0 expected files (dev, file, mode, content) */
static const struct cam_expect cam_expected[] = {
	{ "rear",   "rear_sensorid",    0444, "36\n" },
	{ "rear",   "rear2_sensorid",   0444, "33\n" },
	{ "rear",   "rear_camfw",       0444, "NULL NG_FWCDFW1CD1CD4\n" },
	{ "rear",   "rear2_camfw",      0444, "NULL NG_FWCDFW1CD1CD4\n" },
	{ "rear",   "ssrm_camera_info", 0644, "" },
	{ "front",  "front_sensorid",   0444, "31\n" },
	{ "front",  "front_camfw",      0444, "NULL NG_CD3\n" },
	{ "secure", "secure_sensorid",  0444, "306\n" },
	{ "flash",  "rear_flash",       0664, "15\n" },
};

static const char * const cam_expected_devs[] = {
	"rear", "front", "secure", "flash",
};

/* Files that 4.9 had or the HAL names, deliberately absent in M0. */
static const struct {
	const char *dev;
	const char *file;
} cam_absent[] = {
	{ "rear",  "fw_update" },
	{ "rear",  "rear_awb_master" },
	{ "rear",  "rear_awb_module" },
	{ "rear",  "rear_sensorid_exif" },
	{ "rear",  "rear2_sensorid_exif" },
	{ "rear",  "rear_mtf_exif" },
	{ "rear",  "rear_mtf2_exif" },
	{ "rear",  "rear2_mtf_exif" },
	{ "rear",  "rear3_sensorid" },
	{ "rear",  "rear3_camfw" },
	{ "front", "front_sensorid_exif" },
	{ "front", "front_mtf_exif" },
	{ "front", "front2_sensorid" },
	{ "front", "front2_camfw" },
	{ "flash", "rear_flash2" },
	{ "flash", "rear_flash3" },
	{ "flash", "front_flash" },
	{ "flash", "irled_torch" },
};

/* Why the tests must not run now, or NULL. */
static const char *cam_test_live_instance(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL,
							 CAM_COMPATIBLE);

	of_node_put(np);
	if (np)
		return "live DT has a " CAM_COMPATIBLE " node";
	if (atomic_read(&cam_claimed) ||
	    class_is_registered(&crownlte_camera_class))
		return "a non-test instance owns class camera";
	return NULL;
}

/* Skip (not fail) when a real node or instance exists: never touch it. */
static int cam_test_init(struct kunit *test)
{
	const char *why = cam_test_live_instance();

	if (why)
		kunit_skip(test, "%s", why);
	return 0;
}

static int cam_test_count_dev(struct device *dev, void *data)
{
	(*(unsigned int *)data)++;
	return 0;
}

static unsigned int cam_test_class_devices(void)
{
	unsigned int n = 0;

	if (class_is_registered(&crownlte_camera_class))
		class_for_each_device(&crownlte_camera_class, NULL, &n,
				      cam_test_count_dev);
	return n;
}

static struct platform_device *cam_test_pdev(struct kunit *test,
					     const char *path)
{
	struct platform_device *pdev;
	struct device_node *np;

	np = of_find_node_by_path(path);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, np);
	of_node_put_kunit(test, np);

	/*
	 * The overlay notifier creates the platform device when the root bus
	 * is populated; otherwise create it here (OF_POPULATED makes the
	 * overlay removal destroy it either way).
	 */
	pdev = of_find_device_by_node(np);
	if (!pdev) {
		pdev = of_platform_device_create(np, NULL, NULL);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
		get_device(&pdev->dev);
	}
	return pdev;
}

static bool cam_test_bound(struct platform_device *pdev)
{
	bool bound;

	device_lock(&pdev->dev);
	bound = pdev->dev.driver == &crownlte_cam_driver.driver;
	device_unlock(&pdev->dev);
	return bound;
}

static struct device_attribute *cam_test_find_attr(struct device *dev,
						   const char *name)
{
	const struct attribute_group **g;
	struct attribute **a;

	for (g = dev->groups; g && *g; g++)
		for (a = (*g)->attrs; *a; a++)
			if (!strcmp((*a)->name, name))
				return container_of(*a, struct device_attribute,
						    attr);
	return NULL;
}

static unsigned int cam_test_count_attrs(struct device *dev)
{
	const struct attribute_group **g;
	struct attribute **a;
	unsigned int n = 0;

	for (g = dev->groups; g && *g; g++)
		for (a = (*g)->attrs; *a; a++)
			n++;
	return n;
}

static struct device *cam_test_cdev(struct kunit *test, const char *name)
{
	struct device *d = class_find_device_by_name(&crownlte_camera_class,
						     name);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, d);
	return d;
}

/* Apply the good overlay; the driver must have bound. */
static void cam_test_good(struct kunit *test)
{
	struct platform_device *pdev;

	KUNIT_ASSERT_EQ(test, 0,
			of_overlay_apply_kunit(test,
					       crownlte_camera_sysfs_test));
	pdev = cam_test_pdev(test, CAM_TEST_NODE);
	KUNIT_ASSERT_TRUE(test, cam_test_bound(pdev));
	put_device(&pdev->dev);
}

/* No node: no class, nothing under /sys/class/camera. */
static void cam_test_no_node(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, class_is_registered(&crownlte_camera_class));
	KUNIT_EXPECT_EQ(test, 0, atomic_read(&cam_claimed));
}

/* Devices, paths, parents, the exact file set, modes and contents. */
static void cam_test_layout(struct kunit *test)
{
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	unsigned int i, nexp;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	cam_test_good(test);
	KUNIT_EXPECT_TRUE(test, class_is_registered(&crownlte_camera_class));
	KUNIT_EXPECT_EQ(test, ARRAY_SIZE(cam_expected_devs),
			cam_test_class_devices());

	for (i = 0; i < ARRAY_SIZE(cam_expected_devs); i++) {
		const char *name = cam_expected_devs[i];
		struct device *d = cam_test_cdev(test, name);
		char *path = kobject_get_path(&d->kobj, GFP_KERNEL);
		char *want = kasprintf(GFP_KERNEL, "/devices/virtual/camera/%s",
				       name);
		unsigned int j;

		KUNIT_EXPECT_NULL(test, d->parent);
		KUNIT_EXPECT_EQ(test, 0, (int)MAJOR(d->devt));
		KUNIT_EXPECT_STREQ(test, want, path);
		kfree(want);
		kfree(path);

		for (j = 0, nexp = 0; j < ARRAY_SIZE(cam_expected); j++)
			if (!strcmp(cam_expected[j].dev, name))
				nexp++;
		KUNIT_EXPECT_EQ_MSG(test, nexp, cam_test_count_attrs(d),
				    "file count of camera/%s", name);
		/* "dev" exists only with a dev_t; there must be none. */
		KUNIT_EXPECT_NULL(test, kernfs_find_and_get(d->kobj.sd, "dev"));
		put_device(d);
	}

	for (i = 0; i < ARRAY_SIZE(cam_expected); i++) {
		const struct cam_expect *e = &cam_expected[i];
		struct device *d = cam_test_cdev(test, e->dev);
		struct device_attribute *da = cam_test_find_attr(d, e->file);
		struct kernfs_node *kn = kernfs_find_and_get(d->kobj.sd,
							     e->file);
		ssize_t len;

		KUNIT_EXPECT_NOT_NULL_MSG(test, kn, "%s/%s", e->dev, e->file);
		if (kn) {
			KUNIT_EXPECT_EQ_MSG(test, (unsigned int)e->mode,
					    (unsigned int)(kn->mode & 0777),
					    "%s/%s", e->dev, e->file);
			kernfs_put(kn);
		}
		KUNIT_ASSERT_NOT_NULL_MSG(test, da, "%s/%s", e->dev, e->file);
		KUNIT_EXPECT_EQ(test, (unsigned int)e->mode,
				(unsigned int)da->attr.mode);
		KUNIT_EXPECT_EQ_MSG(test, !!(e->mode & 0222), !!da->store,
				    "%s/%s store", e->dev, e->file);
		memset(buf, 0x5a, PAGE_SIZE);
		len = da->show(d, da, buf);
		KUNIT_EXPECT_EQ_MSG(test, (ssize_t)strlen(e->show), len,
				    "%s/%s", e->dev, e->file);
		/* Exact bytes, trailing newline included. */
		if (len == (ssize_t)strlen(e->show))
			KUNIT_EXPECT_MEMEQ_MSG(test, e->show, buf, len,
					       "%s/%s", e->dev, e->file);
		put_device(d);
	}

	for (i = 0; i < ARRAY_SIZE(cam_absent); i++) {
		struct device *d = cam_test_cdev(test, cam_absent[i].dev);
		struct kernfs_node *kn = kernfs_find_and_get(d->kobj.sd,
							     cam_absent[i].file);

		KUNIT_EXPECT_NULL_MSG(test, kn, "%s/%s must not exist",
				      cam_absent[i].dev, cam_absent[i].file);
		kernfs_put(kn);
		KUNIT_EXPECT_NULL(test, cam_test_find_attr(d,
							   cam_absent[i].file));
		put_device(d);
	}

	/* No "ois" device (decision in camera-m0.md). */
	KUNIT_EXPECT_NULL(test, class_find_device_by_name(&crownlte_camera_class,
							  "ois"));
}

static ssize_t cam_test_store(struct kunit *test, const char *dev,
			      const char *file, const char *val)
{
	struct device *d = cam_test_cdev(test, dev);
	struct device_attribute *da = cam_test_find_attr(d, file);
	ssize_t ret;

	KUNIT_ASSERT_NOT_NULL(test, da);
	KUNIT_ASSERT_NOT_NULL(test, da->store);
	ret = da->store(d, da, val, strlen(val));
	put_device(d);
	return ret;
}

static ssize_t cam_test_show(struct kunit *test, const char *dev,
			     const char *file, char *buf)
{
	struct device *d = cam_test_cdev(test, dev);
	struct device_attribute *da = cam_test_find_attr(d, file);
	ssize_t ret;

	KUNIT_ASSERT_NOT_NULL(test, da);
	ret = da->show(d, da, buf);
	put_device(d);
	return ret;
}

/* Store behaviour of the two writable files. */
static void cam_test_writes(struct kunit *test)
{
	static const struct {
		const char *val;
		ssize_t ret;	/* 0 means "returns the count" */
	} flash[] = {
		{ "0", 0 }, { "0\n", 0 }, { "00", 0 }, { "+0", 0 },
		{ "1", -EOPNOTSUPP }, { "1\n", -EOPNOTSUPP },
		{ "100", -EOPNOTSUPP }, { "200", -EOPNOTSUPP },
		{ "1001", -EOPNOTSUPP }, { "1009", -EOPNOTSUPP },
		{ "2015", -EOPNOTSUPP }, { "4294967295", -EOPNOTSUPP },
		{ "", -EINVAL }, { "\n", -EINVAL }, { "-1", -EINVAL },
		{ "on", -EINVAL }, { "0x1", -EINVAL }, { " 1", -EINVAL },
		{ "1 2", -EINVAL }, { "4294967296", -EINVAL },
	};
	static const char * const ssrm[] = {
		"1 0 15 30 1920 1080 1", "0 0", "", "garbage\n",
	};
	char *big = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, big);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	cam_test_good(test);

	for (i = 0; i < ARRAY_SIZE(flash); i++) {
		ssize_t want = flash[i].ret ? flash[i].ret :
			       (ssize_t)strlen(flash[i].val);

		KUNIT_EXPECT_EQ_MSG(test, want,
				    cam_test_store(test, "flash", "rear_flash",
						   flash[i].val),
				    "rear_flash <- \"%s\"", flash[i].val);
	}
	for (i = 0; i < ARRAY_SIZE(ssrm); i++)
		KUNIT_EXPECT_EQ(test, (ssize_t)strlen(ssrm[i]),
				cam_test_store(test, "rear", "ssrm_camera_info",
					       ssrm[i]));
	/* A long write is accepted whole. */
	memset(big, 'x', PAGE_SIZE - 1);
	KUNIT_EXPECT_EQ(test, (ssize_t)(PAGE_SIZE - 1),
			cam_test_store(test, "rear", "ssrm_camera_info", big));

	/* Reads are unchanged by writes. */
	KUNIT_EXPECT_EQ(test, 0,
			cam_test_show(test, "rear", "ssrm_camera_info", buf));
	KUNIT_EXPECT_EQ(test, 3, cam_test_show(test, "flash", "rear_flash", buf));
	KUNIT_EXPECT_MEMEQ(test, "15\n", buf, 3);
}

/*
 * Each attribute prints its first-read line exactly once: count the lines
 * the print path itself counts, over repeated reads and writes.
 */
static void cam_test_log_once(struct kunit *test)
{
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	struct crownlte_cam *cam;
	struct device *d;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	cam_test_good(test);
	d = cam_test_cdev(test, "rear");
	cam = dev_get_drvdata(d);
	put_device(d);
	KUNIT_ASSERT_NOT_NULL(test, cam);
	KUNIT_EXPECT_EQ(test, 0, atomic_read(&cam->log_lines));

	for (i = 0; i < 3; i++)
		cam_test_show(test, "rear", "rear_sensorid", buf);
	KUNIT_EXPECT_EQ(test, 1, atomic_read(&cam->log_lines));

	for (i = 0; i < 2; i++)
		cam_test_show(test, "rear", "rear_camfw", buf);
	KUNIT_EXPECT_EQ(test, 2, atomic_read(&cam->log_lines));

	/* Writes print nothing; a read after them prints once. */
	cam_test_store(test, "flash", "rear_flash", "0");
	cam_test_store(test, "flash", "rear_flash", "1");
	cam_test_store(test, "rear", "ssrm_camera_info", "0 0");
	KUNIT_EXPECT_EQ(test, 2, atomic_read(&cam->log_lines));
	for (i = 0; i < 2; i++)
		cam_test_show(test, "flash", "rear_flash", buf);
	KUNIT_EXPECT_EQ(test, 3, atomic_read(&cam->log_lines));

	/* Every file once more: only the six not yet read print. */
	for (i = 0; i < ARRAY_SIZE(cam_expected); i++) {
		cam_test_show(test, cam_expected[i].dev, cam_expected[i].file,
			      buf);
		cam_test_show(test, cam_expected[i].dev, cam_expected[i].file,
			      buf);
	}
	KUNIT_EXPECT_EQ(test, (int)ARRAY_SIZE(cam_expected),
			atomic_read(&cam->log_lines));
}

/* The overlay removal unbinds: class and claim go away. */
static void cam_test_remove(struct kunit *test)
{
	struct kunit fake;

	kunit_init_test(&fake, "fake test", NULL);
	KUNIT_ASSERT_EQ(test, fake.status, KUNIT_SUCCESS);
	KUNIT_ASSERT_EQ(test, 0,
			of_overlay_apply_kunit(&fake,
					       crownlte_camera_sysfs_test));
	KUNIT_EXPECT_TRUE(test, class_is_registered(&crownlte_camera_class));
	KUNIT_EXPECT_EQ(test, 1, atomic_read(&cam_claimed));
	kunit_cleanup(&fake);
	KUNIT_EXPECT_FALSE(test, class_is_registered(&crownlte_camera_class));
	KUNIT_EXPECT_EQ(test, 0, atomic_read(&cam_claimed));
}

/* A bad node must not bind and must leave nothing behind. */
static void cam_test_expect_unbound(struct kunit *test)
{
	struct platform_device *pdev = cam_test_pdev(test, CAM_TEST_NODE);

	KUNIT_EXPECT_FALSE(test, cam_test_bound(pdev));
	put_device(&pdev->dev);
	KUNIT_EXPECT_FALSE(test, class_is_registered(&crownlte_camera_class));
	KUNIT_EXPECT_EQ(test, 0, atomic_read(&cam_claimed));
}

static void cam_test_id_zero(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, 0,
			of_overlay_apply_kunit(test,
					       crownlte_camera_sysfs_test_zero));
	cam_test_expect_unbound(test);
}

static void cam_test_id_missing(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, 0,
			of_overlay_apply_kunit(test,
					       crownlte_camera_sysfs_test_missing));
	cam_test_expect_unbound(test);
}

static void cam_test_id_too_big(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, 0,
			of_overlay_apply_kunit(test,
					       crownlte_camera_sysfs_test_big));
	cam_test_expect_unbound(test);
}

/*
 * DT gate: a platform device named like the driver, with the same IDs as
 * software-node properties and no OF node, matches by name but must not
 * bind.
 */
static void cam_test_swnode_refused(struct kunit *test)
{
	static const struct property_entry props[] = {
		PROPERTY_ENTRY_U32("samsung,rear-sensor-id", 36),
		PROPERTY_ENTRY_U32("samsung,front-sensor-id", 31),
		PROPERTY_ENTRY_U32("samsung,rear2-sensor-id", 33),
		PROPERTY_ENTRY_U32("samsung,secure-sensor-id", 306),
		{ }
	};
	const struct platform_device_info info = {
		.name = CAM_DRV_NAME,
		.id = PLATFORM_DEVID_NONE,
		.properties = props,
	};
	struct platform_device *pdev = platform_device_register_full(&info);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	KUNIT_EXPECT_NULL(test, pdev->dev.of_node);
	KUNIT_EXPECT_FALSE(test, cam_test_bound(pdev));
	KUNIT_EXPECT_FALSE(test, class_is_registered(&crownlte_camera_class));
	KUNIT_EXPECT_EQ(test, 0, atomic_read(&cam_claimed));
	platform_device_unregister(pdev);
}

/* Two nodes: one binds, the other fails with -EBUSY; 4 devices. */
static void cam_test_two_nodes(struct kunit *test)
{
	struct platform_device *a, *b;

	KUNIT_ASSERT_EQ(test, 0,
			of_overlay_apply_kunit(test,
					       crownlte_camera_sysfs_test_two));
	a = cam_test_pdev(test, CAM_TEST_NODE);
	b = cam_test_pdev(test, CAM_TEST_NODE2);
	KUNIT_EXPECT_EQ(test, 1, cam_test_bound(a) + cam_test_bound(b));
	put_device(&a->dev);
	put_device(&b->dev);
	KUNIT_EXPECT_EQ(test, ARRAY_SIZE(cam_expected_devs),
			cam_test_class_devices());
}

/* The skip check sees a bound instance (here: the test's own). */
static void cam_test_skip_check(struct kunit *test)
{
	KUNIT_EXPECT_NULL(test, cam_test_live_instance());
	cam_test_good(test);
	KUNIT_EXPECT_NOT_NULL(test, cam_test_live_instance());
}

/* Still nothing after the overlays of the cases above are gone. */
static void cam_test_no_node_after(struct kunit *test)
{
	cam_test_no_node(test);
	KUNIT_EXPECT_NULL(test, of_find_node_by_path(CAM_TEST_NODE));
}

static struct kunit_case crownlte_cam_test_cases[] = {
	KUNIT_CASE(cam_test_no_node),
	KUNIT_CASE(cam_test_layout),
	KUNIT_CASE(cam_test_writes),
	KUNIT_CASE(cam_test_log_once),
	KUNIT_CASE(cam_test_remove),
	KUNIT_CASE(cam_test_id_zero),
	KUNIT_CASE(cam_test_id_missing),
	KUNIT_CASE(cam_test_id_too_big),
	KUNIT_CASE(cam_test_swnode_refused),
	KUNIT_CASE(cam_test_two_nodes),
	KUNIT_CASE(cam_test_skip_check),
	KUNIT_CASE(cam_test_no_node_after),
	{}
};

static struct kunit_suite crownlte_cam_test_suite = {
	.name = "crownlte-camera-sysfs",
	.init = cam_test_init,
	.test_cases = crownlte_cam_test_cases,
};

kunit_test_suite(crownlte_cam_test_suite);
